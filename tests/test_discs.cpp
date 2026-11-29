// SPDX-License-Identifier: EUPL-1.2
// A version's discs: the cache, the placeholders, the Wine drive, checks.

#include "core/build.h"
#include "core/disc.h"
#include "core/discs.h"
#include "core/game.h"
#include "core/launchspec.h"
#include "core/supervisor.h"
#include "core/util.h"
#include "core/validate.h"
#include "core/wineprefix.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace tb;

namespace {

struct Item {
    QString name;
    QByteArray data;
};

void put(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(data);
}

QByteArray get(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void writeZip(const QString &path, const QList<Item> &entries)
{
    QFile::remove(path);
    QDir().mkpath(QFileInfo(path).absolutePath());
    archive *a = archive_write_new();
    archive_write_set_format_zip(a);
    QVERIFY(archive_write_open_filename(a, enc(path).constData()) == ARCHIVE_OK);
    for (const Item &e : entries) {
        archive_entry *en = archive_entry_new();
        archive_entry_set_pathname(en, enc(e.name).constData());
        archive_entry_set_filetype(en, AE_IFREG);
        archive_entry_set_perm(en, 0644);
        archive_entry_set_size(en, e.data.size());
        archive_write_header(a, en);
        archive_write_data(a, e.data.constData(), size_t(e.data.size()));
        archive_entry_free(en);
    }
    archive_write_close(a);
    archive_write_free(a);
}

// An ISO 9660 image of `entries` named `label`, with or without Joliet.
QByteArray isoOf(const QList<Item> &entries, const char *label, bool joliet = true)
{
    QTemporaryDir d;
    const QString path = d.filePath(QStringLiteral("x.iso"));
    archive *a = archive_write_new();
    archive_write_set_format_iso9660(a);
    archive_write_set_option(a, "iso9660", "volume-id", label);
    if (!joliet)
        archive_write_set_option(a, "iso9660", "joliet", nullptr);
    archive_write_open_filename(a, enc(path).constData());
    for (const Item &e : entries) {
        archive_entry *en = archive_entry_new();
        archive_entry_set_pathname(en, enc(e.name).constData());
        archive_entry_set_filetype(en, AE_IFREG);
        archive_entry_set_perm(en, 0644);
        archive_entry_set_size(en, e.data.size());
        archive_write_header(a, en);
        archive_write_data(a, e.data.constData(), size_t(e.data.size()));
        archive_entry_free(en);
    }
    archive_write_close(a);
    archive_write_free(a);
    return get(path);
}

// The same sectors as MODE1/2352.
QByteArray rawOf(const QByteArray &iso)
{
    QByteArray out;
    for (qsizetype i = 0; i < iso.size(); i += 2048) {
        QByteArray s(2352, '\0');
        s.replace(0, 12, QByteArray("\x00\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x00", 12));
        s[15] = 1;
        s.replace(16, 2048, iso.mid(i, 2048));
        out += s;
    }
    return out;
}

// Sector of the first volume descriptor of `type` (2: Joliet's).
int descriptorAt(const QByteArray &iso, int type)
{
    for (int s = 16; s < 48 && (s + 1) * 2048 <= iso.size(); ++s)
        if (uchar(iso.at(s * 2048)) == type)
            return s;
    return -1;
}

// What Windows (and Wine) computes from a volume descriptor.
quint32 serialOf(const QByteArray &iso, int sector)
{
    uchar sum[4] = {0, 0, 0, 0};
    for (int i = 0; i < 2048; ++i)
        sum[i % 4] += uchar(iso.at(sector * 2048 + i));
    return quint32(sum[0]) << 24 | quint32(sum[1]) << 16 | quint32(sum[2]) << 8 | sum[3];
}

const QByteArray kCue = "FILE \"GAME.BIN\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n";

QString docOf(const QString &body)
{
    return QStringLiteral(R"({"schema":1,"id":"cd","title":"CD","versions":[%1]})").arg(body);
}

Game gameOf(const QString &folder, const QString &versions)
{
    put(folder + QStringLiteral("/trebucket.json"), docOf(versions).toUtf8());
    Game g = Game::load(folder);
    if (!g.loadError.isEmpty())
        qWarning("%s", qPrintable(g.loadError));
    return g;
}

QStringList issuesOf(const Issues &issues, const QString &pattern)
{
    const QRegularExpression with(pattern);
    QStringList seen;
    for (const Issue &i : issues)
        if (with.match(i.path).hasMatch())
            seen << QStringLiteral("%1 %2").arg(i.level == Issue::Error ? QLatin1String("E") : QLatin1String("W"),
                                                i.path);
    seen.sort();
    return seen;
}

} // namespace

class TestDiscs : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

private Q_SLOTS:
    void initTestCase() { qputenv("TREBUCKET_CONFIG_DIR", m_dir.filePath(QStringLiteral("config")).toUtf8()); }

    void namesOfTheFilesAnImageNeeds()
    {
        QTemporaryDir d;
        put(d.filePath(QStringLiteral("a.cue")),
            "FILE \"sub\\Track 01.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
            "FILE \"track 01.BIN\" BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n"
            "FILE \"Track 02.bin\" BINARY\n  TRACK 03 AUDIO\n    INDEX 01 00:00:00\n");
        QString why;
        auto names = discFileNames(d.filePath(QStringLiteral("a.cue")), &why);
        QVERIFY2(names, qPrintable(why));
        QCOMPARE(*names, (QStringList{QStringLiteral("Track 01.bin"), QStringLiteral("Track 02.bin")}));

        put(d.filePath(QStringLiteral("bad.cue")), "FILE \"..\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
        QVERIFY(!discFileNames(d.filePath(QStringLiteral("bad.cue")), &why));

        put(d.filePath(QStringLiteral("plain.iso")), isoOf({{QStringLiteral("A.TXT"), "a"}}, "PLAIN"));
        names = discFileNames(d.filePath(QStringLiteral("plain.iso")), &why);
        QVERIFY(names && names->isEmpty());
    }

    void labelAndSerial()
    {
        QTemporaryDir d;
        const QByteArray plain = isoOf({{QStringLiteral("A.TXT"), "a"}}, "GAME_CD2", false);
        QCOMPARE(descriptorAt(plain, 2), -1);
        put(d.filePath(QStringLiteral("p.iso")), plain);
        QString why;
        auto vol = discVolume(d.filePath(QStringLiteral("p.iso")), &why);
        QVERIFY2(vol, qPrintable(why));
        QCOMPARE(vol->label, QStringLiteral("GAME_CD2"));
        QCOMPARE(vol->serial, serialOf(plain, 16));

        // Joliet's name wins, and its descriptor gives the serial.
        QByteArray joliet = isoOf({{QStringLiteral("A.TXT"), "a"}}, "GAME_CD2");
        const int at = descriptorAt(joliet, 2);
        QVERIFY(at > 16);
        QByteArray name(32, '\0');
        const QString wanted = QStringLiteral("Castle of Sand II");
        for (int i = 0; i < 16; ++i) {
            const QChar c = i < wanted.size() ? wanted.at(i) : QLatin1Char(' ');
            name[2 * i] = char(c.unicode() >> 8);
            name[2 * i + 1] = char(c.unicode() & 0xff);
        }
        joliet.replace(at * 2048 + 40, 32, name);
        put(d.filePath(QStringLiteral("j.iso")), joliet);
        vol = discVolume(d.filePath(QStringLiteral("j.iso")), &why);
        QVERIFY2(vol, qPrintable(why));
        QCOMPARE(vol->label, QStringLiteral("Castle of Sand I"));
        QCOMPARE(vol->serial, serialOf(joliet, at));

        // A cue+bin is read through its data track.
        put(d.filePath(QStringLiteral("c/GAME.BIN")), rawOf(plain));
        put(d.filePath(QStringLiteral("c/game.cue")), kCue);
        vol = discVolume(d.filePath(QStringLiteral("c/game.cue")), &why);
        QVERIFY2(vol, qPrintable(why));
        QCOMPARE(vol->label, QStringLiteral("GAME_CD2"));
        QCOMPARE(vol->serial, serialOf(plain, 16));
    }

    void slotsDrivesAndPlaceholders()
    {
        QTemporaryDir d;
        const QString work = d.filePath(QStringLiteral("work"));
        const Game g = gameOf(d.filePath(QStringLiteral("game")), QStringLiteral(R"(
            {"id":"main","runner":"native","executable":"./x","workRoot":"%1",
             "arguments":["{disc}","{disc2}","{discs}","{discs_e}","{disc_e}","{disc_d}"],
             "source":{"type":"layers","layers":[{"path":"base.zip"}]},
             "discs":[{"image":"cd/Game.cue"},
                      {"archive":"discs.zip","image":"x/game.cue"},
                      {"image":"Other Disc.iso","drive":"E"},
                      {"image":"cd2/game.CUE","inserted":true}]})")
                                                                  .arg(work));
        const Version v = *g.version(QStringLiteral("main"));
        QCOMPARE(v.discs.size(), 4);
        QVERIFY(v.keepDataTrackCache);
        QCOMPARE(v.discs.at(2).drive, QStringLiteral("e"));

        const QString root = work + QStringLiteral("/cd@main.discs");
        QCOMPARE(discCacheRoot(g, v), root);
        const QList<DiscSlot> slots = discSlots(g, v);
        QCOMPARE(slots.size(), 4);
        QCOMPARE(slots.at(0).dir, root + QStringLiteral("/Game.cue"));
        QCOMPARE(slots.at(0).image, g.folder + QStringLiteral("/cd/Game.cue"));
        QVERIFY(!slots.at(0).packed);
        QCOMPARE(slots.at(1).dir, root + QStringLiteral("/game.cue-2"));
        QCOMPARE(slots.at(1).image, root + QStringLiteral("/game.cue-2/image/game.cue"));
        QCOMPARE(slots.at(1).files, root + QStringLiteral("/game.cue-2/files"));
        QVERIFY(slots.at(1).packed);
        QCOMPARE(slots.at(2).dir, root + QStringLiteral("/Other_Disc.iso"));
        QCOMPARE(slots.at(3).dir, root + QStringLiteral("/game.CUE-3"));

        const auto drives = discDrives(v);
        QCOMPARE(drives.size(), 2);
        QCOMPARE(drives.at(0).first, QStringLiteral("d"));
        QCOMPARE(drives.at(0).second, (QList<int>{3, 0, 1}));
        QCOMPARE(drives.at(1).first, QStringLiteral("e"));
        QCOMPARE(drives.at(1).second, QList<int>{2});

        const LaunchSpec s = buildLaunchSpec(g, v, d.filePath(QStringLiteral("run")));
        QVERIFY2(s.errors.isEmpty(), qPrintable(s.errors.join(QLatin1Char('\n'))));
        const QString img3 = g.folder + QStringLiteral("/cd2/game.CUE");
        const QStringList want{img3,
                               slots.at(1).image,
                               QStringLiteral("\"%1\" \"%2\" \"%3\"").arg(img3, slots.at(0).image, slots.at(1).image),
                               QStringLiteral("\"%1\"").arg(slots.at(2).image),
                               slots.at(2).image,
                               img3};
        QCOMPARE(s.argv.mid(s.argv.size() - want.size()), want);

        // Discs that are not there, and names that are not discs.
        Placeholders ph = s.ph;
        QStringList unknown, problems;
        QCOMPARE(expandPlaceholders(QStringLiteral("{disc5}|{disc_f}|{discs3}|{disco}|{disc0}"), ph, &unknown, nullptr,
                                    &problems),
                 QStringLiteral("||{discs3}|{disco}|{disc0}"));
        QCOMPARE(unknown, (QStringList{QStringLiteral("discs3"), QStringLiteral("disco"), QStringLiteral("disc0")}));
        QCOMPARE(problems.size(), 2);
        QVERIFY(problems.at(0).contains(QLatin1String("no disc 5")));
        QVERIFY(problems.at(1).contains(QLatin1String("no disc in drive f")));

        // A version without discs: an error, not an empty argument nobody sees.
        const Game none = gameOf(d.filePath(QStringLiteral("none")), QStringLiteral(R"(
            {"id":"main","runner":"native","executable":"./x","arguments":["-c","imgmount d {discs} -t iso"],
             "source":{"type":"folder","path":"."}})"));
        const LaunchSpec ns = buildLaunchSpec(none, *none.version(QStringLiteral("main")), none.folder);
        QCOMPARE(ns.errors.size(), 1);
        QVERIFY(ns.errors.first().contains(QLatin1String("no discs")));

        // A double quote cannot be carried inside {discs}.
        ph.discImages = {QStringLiteral("/a/\"b\".iso")};
        ph.discDrives = {{QStringLiteral("d"), {0}}};
        problems.clear();
        expandPlaceholders(QStringLiteral("{discs}"), ph, nullptr, nullptr, &problems);
        QCOMPARE(problems.size(), 1);
        QCOMPARE(expandPlaceholders(QStringLiteral("{disc}"), ph, nullptr), QStringLiteral("/a/\"b\".iso"));
    }

    void packedDiscForWine()
    {
        QTemporaryDir d;
        const QString work = d.filePath(QStringLiteral("work"));
        const QString folder = d.filePath(QStringLiteral("game"));
        const QByteArray iso = isoOf({{QStringLiteral("README.TXT"), "first pressing"},
                                      {QStringLiteral("Anims/Intro.smk"), QByteArray(5000, 'v')}},
                                     "GAME_CD2");
        writeZip(folder + QStringLiteral("/discs.zip"),
                 {{QStringLiteral("x/Game.cue"), kCue}, {QStringLiteral("x/game.bin"), rawOf(iso)}});
        const QString body = QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","workRoot":"%1",
             "source":{"type":"layers","layers":[{"path":"base.zip"}]},
             "discs":[{"archive":"discs.zip","image":"x/Game.cue"}%2]})");
        Game g = gameOf(folder, body.arg(work, QString()));
        Version v = *g.version(QStringLiteral("main"));
        const DiscSlot s = discSlots(g, v).first();

        QStringList logs, warns;
        DiscPrepareContext ctx;
        ctx.files = true;
        ctx.log = [&](const QString &m) { logs << m; };
        QString err;
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QVERIFY2(warns.isEmpty(), qPrintable(warns.join(QLatin1Char('\n'))));
        QCOMPARE(s.image, discCacheRoot(g, v) + QStringLiteral("/Game.cue/image/Game.cue"));
        QCOMPARE(get(s.image), kCue);
        // The companion by the name the cue gives it.
        const QString bin = QFileInfo(s.image).absolutePath() + QStringLiteral("/GAME.BIN");
        QCOMPARE(get(bin), rawOf(iso));
        QCOMPARE(get(s.files + QStringLiteral("/README.TXT")), QByteArray("first pressing"));
        QCOMPARE(get(s.files + QStringLiteral("/Anims/Intro.smk")).size(), 5000);
        const int at = descriptorAt(iso, 2);
        QCOMPARE(get(s.files + QStringLiteral("/.windows-label")), QByteArray("GAME_CD2"));
        QCOMPARE(get(s.files + QStringLiteral("/.windows-serial")),
                 QByteArray::number(serialOf(iso, at), 16).rightJustified(8, '0') + '\n');
        for (const QString &f : {bin, s.image, s.files + QStringLiteral("/README.TXT")}) {
            struct stat st;
            QCOMPARE(::stat(enc(f).constData(), &st), 0);
            QCOMPARE(int(st.st_mode & 0777), 0444);
        }
        // The tracks for the CD audio driver, with the paths in the cache.
        const qint64 n = iso.size() / 2048;
        QCOMPARE(get(s.files + QStringLiteral("/.trebucket-cd")),
                 "trebucket-cd 1\nleadout " + QByteArray::number(n) + "\ntrack 1 data 0 " + QByteArray::number(n)
                     + " 2352 0 " + bin.toUtf8() + '\n');
        QVERIFY(!QFileInfo::exists(s.dir + QStringLiteral("/.image.tmp")));
        QVERIFY(!QFileInfo::exists(s.dir + QStringLiteral("/.files.tmp")));
        QVERIFY(!QFileInfo::exists(keptBuildDir(g, v)));   // beside the build, never in it

        // Nothing changed: nothing is taken out again.
        logs.clear();
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QCOMPARE(logs, QStringList());

        // A cache from before the descriptor (or moved) gets one.
        QString e;
        {
            const QString stampPath = s.dir + QStringLiteral("/stamp.json");
            QJsonObject stamp = *readJsonObject(stampPath);
            QCOMPARE(stamp.value(QLatin1String("cd")).toInt(), 1);
            QCOMPARE(stamp.value(QLatin1String("cdDir")).toString(), s.dir);
            stamp.remove(QStringLiteral("cd"));
            QVERIFY(atomicWrite(stampPath, toJson(stamp), &e));
            QVERIFY(QFile::remove(s.files + QStringLiteral("/.trebucket-cd")));
            QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
            QVERIFY(get(s.files + QStringLiteral("/.trebucket-cd")).startsWith("trebucket-cd 1\n"));
            QCOMPARE(readJsonObject(stampPath)->value(QLatin1String("cd")).toInt(), 1);
        }

        // A part deleted by hand comes back.
        QVERIFY(removeTree(s.files, s.dir, &e));
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QCOMPARE(get(s.files + QStringLiteral("/README.TXT")), QByteArray("first pressing"));

        // A changed archive is taken out again.
        const QByteArray iso2 = isoOf({{QStringLiteral("README.TXT"), "second pressing"}}, "GAME_CD2");
        writeZip(folder + QStringLiteral("/discs.zip"),
                 {{QStringLiteral("x/Game.cue"), kCue}, {QStringLiteral("x/GAME.BIN"), rawOf(iso2)}});
        logs.clear();
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QVERIFY(logs.join(QLatin1Char('\n')).contains(QLatin1String("changed")));
        QCOMPARE(get(s.files + QStringLiteral("/README.TXT")), QByteArray("second pressing"));
        QVERIFY(!QFileInfo::exists(s.files + QStringLiteral("/Anims")));

        // Offline: the archive cannot be reached, the cache plays.
        QVERIFY(QFile::rename(folder + QStringLiteral("/discs.zip"), folder + QStringLiteral("/away.zip")));
        warns.clear();
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QCOMPARE(warns.size(), 1);
        QVERIFY(warns.first().contains(QLatin1String("cannot be reached")));
        // ...unless it lacks what is needed.
        QVERIFY(removeTree(s.files, s.dir, &e));
        QVERIFY(!prepareDiscs(g, v, ctx, &warns, &err));
        QVERIFY(err.contains(QLatin1String("not found")));
        QVERIFY(QFile::rename(folder + QStringLiteral("/away.zip"), folder + QStringLiteral("/discs.zip")));

        // A second disc; then the first leaves the list and its dir goes.
        put(folder + QStringLiteral("/cd2.iso"), isoOf({{QStringLiteral("B.TXT"), "b"}}, "CD2"));
        g = gameOf(folder, body.arg(work, QStringLiteral(R"(,{"image":"cd2.iso","drive":"e"})")));
        v = *g.version(QStringLiteral("main"));
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QCOMPARE(get(discSlots(g, v).at(1).files + QStringLiteral("/B.TXT")), QByteArray("b"));
        g = gameOf(folder, QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","workRoot":"%1",
             "source":{"type":"layers","layers":[{"path":"base.zip"}]},
             "discs":[{"image":"cd2.iso","drive":"e"}]})")
                               .arg(work));
        v = *g.version(QStringLiteral("main"));
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QCOMPARE(QDir(discCacheRoot(g, v)).entryList(QDir::Dirs | QDir::NoDotAndDotDot),
                 (QStringList{QStringLiteral("cd2.iso"), QStringLiteral("no-disc")}));

        // The cache goes with the kept build.
        QVERIFY(QDir().mkpath(keptBuildDir(g, v)));
        QVERIFY2(removeBuild(keptBuildDir(g, v), work, false, &err), qPrintable(err));
        QVERIFY(!QFileInfo::exists(discCacheRoot(g, v)));
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        QVERIFY2(dropDiscCache(g, v, &err), qPrintable(err));
        QVERIFY(!QFileInfo::exists(discCacheRoot(g, v)));
        QVERIFY(QFileInfo(work).isDir());
    }

    void folderModeAndRunnersThatReadImages()
    {
        QTemporaryDir d;
        const QString folder = d.filePath(QStringLiteral("game"));
        put(folder + QStringLiteral("/cd/game.iso"), isoOf({{QStringLiteral("A.TXT"), "a"}}, "GAME"));
        put(folder + QStringLiteral("/audio.bin"), QByteArray(2352 * 20, '\0'));
        put(folder + QStringLiteral("/audio.cue"), "FILE \"audio.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n");
        const Game g = gameOf(folder, QStringLiteral(R"(
            {"id":"dos","runner":"native","executable":"./x","source":{"type":"folder","path":"."},
             "discs":[{"image":"cd/game.iso"},{"image":"audio.cue","drive":"e"}]})"));
        const Version v = *g.version(QStringLiteral("dos"));
        QCOMPARE(discCacheRoot(g, v), folder + QStringLiteral("/disc-cache/dos"));

        // DOSBox-X reads the images where they are: nothing to cache.
        QStringList warns;
        QString err;
        QVERIFY2(prepareDiscs(g, v, {}, &warns, &err), qPrintable(err));
        QVERIFY(!QFileInfo::exists(folder + QStringLiteral("/disc-cache")));

        // Wine: the files, and an empty drive for an audio CD.
        DiscPrepareContext ctx;
        ctx.files = true;
        QVERIFY2(prepareDiscs(g, v, ctx, &warns, &err), qPrintable(err));
        const QList<DiscSlot> slots = discSlots(g, v);
        QCOMPARE(get(slots.at(0).files + QStringLiteral("/A.TXT")), QByteArray("a"));
        QVERIFY(QFileInfo(slots.at(1).files).isDir());
        QCOMPARE(QDir(slots.at(1).files).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList{QStringLiteral(".trebucket-cd")});
        // An .iso is one data track of 2048-byte sectors.
        QVERIFY(get(slots.at(0).files + QStringLiteral("/.trebucket-cd")).contains(" data 0 "));
        QVERIFY(get(slots.at(0).files + QStringLiteral("/.trebucket-cd")).contains(" 2048 0 " + folder.toUtf8() + "/cd/game.iso\n"));
        QCOMPARE(get(slots.at(1).files + QStringLiteral("/.trebucket-cd")),
                 "trebucket-cd 1\nleadout 20\ntrack 1 audio 0 20 2352 0 " + folder.toUtf8() + "/audio.bin\n");
        QCOMPARE(warns.size(), 1);
        QVERIFY(warns.first().contains(QLatin1String("no files")));

        QVERIFY2(dropDiscCache(g, v, &err), qPrintable(err));
        QVERIFY(!QFileInfo::exists(folder + QStringLiteral("/disc-cache")));
        QVERIFY(QFileInfo(folder + QStringLiteral("/cd/game.iso")).isFile());

        // A missing image fails the launch.
        QVERIFY(QFile::remove(folder + QStringLiteral("/cd/game.iso")));
        QVERIFY(!prepareDiscs(g, v, {}, &warns, &err));
        QVERIFY(err.contains(QLatin1String("not found")));
    }

    void wineDriveFollowsTheDiscs()
    {
        QTemporaryDir d;
        const QString folder = d.filePath(QStringLiteral("game"));
        const QString prefix = d.filePath(QStringLiteral("prefix"));
        put(folder + QStringLiteral("/a.iso"), isoOf({{QStringLiteral("A.TXT"), "a"}}, "A"));
        put(folder + QStringLiteral("/b.iso"), isoOf({{QStringLiteral("B.TXT"), "b"}}, "B"));
        put(prefix + QStringLiteral("/system.reg"), "WINE REGISTRY Version 2\n");
        put(prefix + QStringLiteral("/.trebucket-prefix.json"), "{}");
        QVERIFY(QDir().mkpath(prefix + QStringLiteral("/dosdevices")));
        QVERIFY(QFile::link(QStringLiteral("/dev/null"), prefix + QStringLiteral("/dosdevices/d::")));
        QVERIFY(QDir().mkpath(prefix + QStringLiteral("/drive_c/windows/system32")));
        QVERIFY(QDir().mkpath(prefix + QStringLiteral("/drive_c/windows/syswow64")));
        const QString wine = d.filePath(QStringLiteral("wine"));
        put(wine, "#!/bin/sh\n");
        QVERIFY(QFile::setPermissions(wine, QFileDevice::ReadOwner | QFileDevice::ExeOwner));

        QList<QStringList> ran;
        QList<QByteArray> imported;
        QStringList warns;
        const auto prepare = [&](const QString &discs, const QString &drives = QString()) {
            const Game g = gameOf(folder, QStringLiteral(R"(
                {"id":"main","runner":"wine","executable":"x.exe","source":{"type":"folder","path":"."},
                 "wine":{"prefix":"%1"%2},"discs":[%3]})")
                                              .arg(prefix, drives, discs));
            const Version v = *g.version(QStringLiteral("main"));
            LaunchSpec s = buildLaunchSpec(g, v, folder);
            s.winePrefix = prefix;
            s.wineBinary = wine;
            s.wineserver = wine;
            WinePrepareContext ctx;
            ctx.game = &g;
            ctx.version = &v;
            ctx.spec = &s;
            ctx.run = [&](const QStringList &argv, const EnvList &, QString *) {
                ran << argv.mid(1);
                if (argv.value(1) == QLatin1String("regedit"))
                    imported << get(prefix + QStringLiteral("/.trebucket-cdaudio.reg"));
                return 0;
            };
            ctx.status = [](const QString &) {};
            ctx.log = [](const QString &) {};
            warns.clear();
            QString err;
            const bool ok = prepareWinePrefix(ctx, &warns, &err);
            if (!ok)
                qWarning("%s", qPrintable(err));
            return ok ? discSlots(g, v) : QList<DiscSlot>();
        };
        const auto target = [&](const char *letter) {
            return QFile::symLinkTarget(prefix + QStringLiteral("/dosdevices/") + QLatin1String(letter) + QLatin1Char(':'));
        };
        const auto marker = [&] {
            return QJsonDocument::fromJson(get(prefix + QStringLiteral("/.trebucket-prefix.json"))).object();
        };

        // The inserted disc is in the drive, as a cdrom with no device.
        auto slots = prepare(QStringLiteral(R"({"image":"a.iso"},{"image":"b.iso","inserted":true})"));
        QCOMPARE(slots.size(), 2);
        QCOMPARE(target("d"), slots.at(1).files);
        QVERIFY(!QFileInfo(prefix + QStringLiteral("/dosdevices/d::")).isSymLink());
        QCOMPARE(marker().value(QLatin1String("discDrives")).toArray(), QJsonArray{QStringLiteral("d")});
        QCOMPARE(marker().value(QLatin1String("driveTypes")).toObject().value(QLatin1String("d")).toString(),
                 QStringLiteral("cdrom"));
        QVERIFY(ran.contains(QStringList{QStringLiteral("reg"), QStringLiteral("add"),
                                         QStringLiteral("HKLM\\Software\\Wine\\Drives"), QStringLiteral("/v"),
                                         QStringLiteral("d:"), QStringLiteral("/d"), QStringLiteral("cdrom"),
                                         QStringLiteral("/f")}));

        // trebucket's CD audio driver, in both halves of the win64 prefix,
        // under the key winmm reads and the one Wine's setup writes.
        const QString sys32 = prefix + QStringLiteral("/drive_c/windows/system32/trbcda.dll");
        const QString wow64 = prefix + QStringLiteral("/drive_c/windows/syswow64/trbcda.dll");
#ifdef TREBUCKET_HAVE_CDAUDIO
        QVERIFY2(warns.isEmpty(), qPrintable(warns.join(QLatin1Char('\n'))));
        QCOMPARE(get(wow64), get(cdAudioDriver(QStringLiteral("i386"))));
        QCOMPARE(get(sys32), get(cdAudioDriver(QStringLiteral("x86_64"))));
        QVERIFY(get(wow64).startsWith("MZ"));
        QCOMPARE(marker().value(QLatin1String("cdaudio")).toString(), QStringLiteral("x86_64 i386"));
        QCOMPARE(imported.size(), 1);
        for (const char *key : {"Software\\Microsoft\\Windows NT\\CurrentVersion\\MCI]",
                                "Software\\Microsoft\\Windows NT\\CurrentVersion\\MCI32]",
                                "Software\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\MCI]",
                                "Software\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\MCI32]"})
            QVERIFY2(imported.first().contains(QByteArray("[HKEY_LOCAL_MACHINE\\") + key + "\r\n\"CDAudio\"=\"trbcda.dll\""),
                     key);
        QVERIFY(!QFileInfo::exists(prefix + QStringLiteral("/.trebucket-cdaudio.reg")));
        // The registry is written once; a changed DLL is copied again.
        QVERIFY(QFile::remove(wow64));
        prepare(QStringLiteral(R"({"image":"a.iso"})"));
        QCOMPARE(imported.size(), 1);
        QCOMPARE(get(wow64), get(cdAudioDriver(QStringLiteral("i386"))));
#else
        QVERIFY(warns.join(QLatin1Char('\n')).contains(QLatin1String("trbcda.dll is not installed")));
        QVERIFY(!QFileInfo::exists(wow64));
        QVERIFY(!marker().contains(QLatin1String("cdaudio")));
#endif

        // Moved to E:, D: is no longer a disc drive.
        ran.clear();
        slots = prepare(QStringLiteral(R"({"image":"a.iso","drive":"e"})"));
        QCOMPARE(target("e"), slots.at(0).files);
        QVERIFY(!QFileInfo(prefix + QStringLiteral("/dosdevices/d:")).isSymLink());
        QVERIFY(ran.contains(QStringList{QStringLiteral("reg"), QStringLiteral("delete"),
                                         QStringLiteral("HKLM\\Software\\Wine\\Drives"), QStringLiteral("/v"),
                                         QStringLiteral("d:"), QStringLiteral("/f")}));

        // A wine.drives entry on a former disc letter is left to it.
        prepare(QString(), QStringLiteral(R"(,"drives":{"E":{"path":"."}})"));
        QCOMPARE(target("e"), folder);
        QVERIFY(!marker().contains(QLatin1String("discDrives")));
#ifdef TREBUCKET_HAVE_CDAUDIO
        // No discs: Wine's driver comes back.
        QCOMPARE(imported.size(), 2);
        QVERIFY(imported.last().contains("\"CDAudio\"=\"mcicda.dll\""));
        QVERIFY(!imported.last().contains("trbcda"));
        QVERIFY(!QFileInfo::exists(sys32));
        QVERIFY(!QFileInfo::exists(wow64));
        QVERIFY(!marker().contains(QLatin1String("cdaudio")));
#endif

        // A prefix trebucket did not make is left alone, with a word if
        // there is audio to miss.
        QVERIFY(QFile::remove(prefix + QStringLiteral("/.trebucket-prefix.json")));
        put(folder + QStringLiteral("/music.bin"), QByteArray(2352 * 10, '\0'));
        put(folder + QStringLiteral("/music.cue"), "FILE \"music.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n");
        const Game g = gameOf(folder, QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","source":{"type":"folder","path":"."},
             "discs":[{"image":"music.cue"}]})"));
        DiscPrepareContext dctx;
        dctx.files = true;
        QString err;
        QVERIFY2(prepareDiscs(g, *g.version(QStringLiteral("main")), dctx, &warns, &err), qPrintable(err));
        imported.clear();
        prepare(QStringLiteral(R"({"image":"music.cue"})"));
        QCOMPARE(imported.size(), 0);
        QVERIFY(!QFileInfo::exists(wow64));
        QVERIFY(warns.join(QLatin1Char('\n')).contains(QLatin1String("audio tracks are not played")));
    }

    // The driver under Wine, end to end: the cache writes the descriptor,
    // prepareWinePrefix makes the prefix and puts the driver in, and a
    // program asks MCI about the disc and plays a track. Without a sound
    // device (Audio=""), so the play is timed by the driver's clock.
    void wineIsToldAboutTheTracks()
    {
#ifndef TREBUCKET_HAVE_CDAUDIO
        QSKIP("built without TREBUCKET_CDAUDIO");
#else
        const QString wine = QStandardPaths::findExecutable(QStringLiteral("wine"));
        const QString wineserver = QStandardPaths::findExecutable(QStringLiteral("wineserver"));
        if (wine.isEmpty() || wineserver.isEmpty())
            QSKIP("no wine");
        const QString mcicheck =
            QFileInfo(cdAudioDriver(QStringLiteral("i386"))).absolutePath() + QStringLiteral("/../mcicheck.exe");
        QVERIFY2(QFileInfo(mcicheck).isFile(), qPrintable(mcicheck));

        QTemporaryDir d;
        const QString folder = d.filePath(QStringLiteral("game"));
        const QString prefix = d.filePath(QStringLiteral("prefix"));
        // A data track, then two audio tracks of a second each.
        QByteArray bin = rawOf(isoOf({{QStringLiteral("GAME.EXE"), "x"}}, "TONES"));
        const int data = int(bin.size() / 2352);
        for (int i = 0; i < 2 * 75 * 588; ++i)
            bin += QByteArray("\x10\x20\x30\x40", 4);
        const auto msf = [](int lba) {
            return QStringLiteral("%1:%2:%3")
                .arg(lba / 4500, 2, 10, QLatin1Char('0'))
                .arg(lba / 75 % 60, 2, 10, QLatin1Char('0'))
                .arg(lba % 75, 2, 10, QLatin1Char('0'));
        };
        put(folder + QStringLiteral("/tones.bin"), bin);
        put(folder + QStringLiteral("/tones.cue"),
            QStringLiteral("FILE \"tones.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
                           "  TRACK 02 AUDIO\n    INDEX 01 %1\n  TRACK 03 AUDIO\n    INDEX 01 %2\n")
                .arg(msf(data), msf(data + 75))
                .toUtf8());
        const Game g = gameOf(folder, QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","source":{"type":"folder","path":"."},
             "wine":{"prefix":"%1"},"discs":[{"image":"tones.cue"}]})")
                                          .arg(prefix));
        const Version v = *g.version(QStringLiteral("main"));
        QStringList warns;
        QString err;
        DiscPrepareContext dctx;
        dctx.files = true;
        QVERIFY2(prepareDiscs(g, v, dctx, &warns, &err), qPrintable(err));

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("WINEPREFIX"), prefix);
        env.insert(QStringLiteral("WINEDEBUG"), QStringLiteral("-all"));
        env.insert(QStringLiteral("WINEDLLOVERRIDES"), QStringLiteral("mscoree,mshtml="));
        QByteArray out;
        const auto run = [&](const QStringList &argv, const EnvList &extra = {}) {
            QProcess p;
            QProcessEnvironment e = env;
            for (const auto &kv : extra)
                e.insert(kv.first, kv.second);
            p.setProcessEnvironment(e);
            p.setProcessChannelMode(QProcess::MergedChannels);
            p.start(argv.first(), argv.mid(1));
            if (!p.waitForFinished(180000)) {
                p.kill();
                p.waitForFinished();
                return -1;
            }
            out = p.readAll();
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() << 8 : -1;
        };

        LaunchSpec s = buildLaunchSpec(g, v, folder);
        s.winePrefix = prefix;
        s.wineBinary = wine;
        s.wineserver = wineserver;
        WinePrepareContext ctx;
        ctx.game = &g;
        ctx.version = &v;
        ctx.spec = &s;
        ctx.run = [&](const QStringList &argv, const EnvList &extra, QString *) { return run(argv, extra); };
        ctx.status = [](const QString &) {};
        ctx.log = [](const QString &) {};
        warns.clear();
        QVERIFY2(prepareWinePrefix(ctx, &warns, &err), qPrintable(err));
        QVERIFY2(warns.isEmpty(), qPrintable(warns.join(QLatin1Char('\n'))));
        QCOMPARE(run({wine, QStringLiteral("reg"), QStringLiteral("add"), QStringLiteral("HKCU\\Software\\Wine\\Drivers"),
                      QStringLiteral("/v"), QStringLiteral("Audio"), QStringLiteral("/d"), QString(), QStringLiteral("/f")}),
                 0);

        QCOMPARE(run({wine, mcicheck, QStringLiteral("open cdaudio"), QStringLiteral("info cdaudio product"),
                      QStringLiteral("status cdaudio number of tracks"), QStringLiteral("status cdaudio type track 1"),
                      QStringLiteral("status cdaudio type track 2"), QStringLiteral("set cdaudio time format tmsf"),
                      QStringLiteral("status cdaudio length track 2"), QStringLiteral("status cdaudio length track 3"),
                      QStringLiteral("play cdaudio from 2 to 3 notify"), QStringLiteral("@notify"),
                      QStringLiteral("5000"), QStringLiteral("status cdaudio mode"),
                      QStringLiteral("status cdaudio position"), QStringLiteral("close cdaudio")}),
                 0);
        const QString text = QString::fromUtf8(out).remove(QLatin1Char('\r'));
        run({wineserver, QStringLiteral("-k")});
        QStringList lines;
        int notifyMs = -1;
        for (const QString &l : text.split(QLatin1Char('\n'))) {
            static const QRegularExpression note(QStringLiteral("^@notify => 1 after (\\d+) ms$"));
            if (const auto m = note.match(l); m.hasMatch())
                notifyMs = m.captured(1).toInt();
            else if (l.contains(QLatin1String(" => ")))
                lines << l;
        }
        const QStringList expected{QStringLiteral("open cdaudio => 0 1"),
                                     QStringLiteral("info cdaudio product => 0 trebucket CD audio"),
                                     QStringLiteral("status cdaudio number of tracks => 0 3"),
                                     QStringLiteral("status cdaudio type track 1 => 0 other"),
                                     QStringLiteral("status cdaudio type track 2 => 0 audio"),
                                     QStringLiteral("set cdaudio time format tmsf => 0 "),
                                     QStringLiteral("status cdaudio length track 2 => 0 00:01:00"),
                                     // A frame less for the last track, as Windows says.
                                     QStringLiteral("status cdaudio length track 3 => 0 00:00:74"),
                                     QStringLiteral("play cdaudio from 2 to 3 notify => 0 "),
                                     QStringLiteral("status cdaudio mode => 0 stopped"),
                                     QStringLiteral("status cdaudio position => 0 03:00:00:00"),
                                     QStringLiteral("close cdaudio => 0 ")};
        for (qsizetype i = 0; i < expected.size(); ++i)
            QCOMPARE(lines.value(i), expected.at(i));
        QCOMPARE(lines.size(), expected.size());
        QVERIFY2(notifyMs >= 800 && notifyMs < 3000, qPrintable(text));
#endif
    }

    // Changing the disc of a running session, with Wine faked: the drive is
    // emptied, the pause passes, then the disc goes in.
    void discChange()
    {
        QTemporaryDir d;
        const QString folder = d.filePath(QStringLiteral("game"));
        const QString prefix = d.filePath(QStringLiteral("prefix"));
        for (const char *n : {"a", "b", "c", "e"})
            put(folder + QLatin1Char('/') + QLatin1String(n) + QStringLiteral(".iso"),
                isoOf({{QLatin1String(n).toString().toUpper() + QStringLiteral(".TXT"), n}}, n));
        QVERIFY(QDir().mkpath(prefix + QStringLiteral("/dosdevices")));
        const Game g = gameOf(folder, QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","source":{"type":"folder","path":"."},
             "discs":[{"image":"a.iso","label":"Install"},{"image":"b.iso"},{"image":"c.iso"},
                      {"image":"e.iso","drive":"e"}]})"));
        const Version v = *g.version(QStringLiteral("main"));
        QCOMPARE(discName(v.discs.at(0)), QStringLiteral("Install"));
        QCOMPARE(discName(v.discs.at(1)), QStringLiteral("b"));
        DiscPrepareContext dctx;
        dctx.files = true;
        QStringList warns;
        QString err;
        QVERIFY2(prepareDiscs(g, v, dctx, &warns, &err), qPrintable(err));
        const QList<DiscSlot> slots = discSlots(g, v);
        const QString noDisc = discCacheRoot(g, v) + QStringLiteral("/no-disc");
        QVERIFY(QFileInfo(noDisc).isDir());
        QVERIFY(QDir(noDisc).isEmpty());
        const auto link = [&](const QString &letter) { return prefix + QStringLiteral("/dosdevices/") + letter + QLatin1Char(':'); };
        const auto point = [&](const QString &letter, const QString &dir) {
            QFile::remove(link(letter));
            return QFile::link(dir, link(letter));
        };
        QVERIFY(point(QStringLiteral("d"), slots.at(0).files));
        QVERIFY(point(QStringLiteral("e"), slots.at(3).files));

        LaunchSpec spec;
        spec.winePrefix = prefix;
        spec.wineBinary = QStringLiteral("/opt/wine/bin/wine");
        spec.env = {{QStringLiteral("WINEARCH"), QStringLiteral("win64")}};
        SessionInfo s;
        s.title = QStringLiteral("Game");
        s.state = QStringLiteral("running");
        s.discs = sessionDiscsInfo(g, v, &spec);
        // Into the registry and back.
        s = SessionInfo::fromJson(s.toJson());

        auto discs = sessionDiscs(s);
        QVERIFY(discs);
        QVERIFY(discs->changeable);
        QCOMPARE(discs->names, (QStringList{QStringLiteral("Install"), QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("e")}));
        QCOMPARE(discs->drives.size(), 2);
        QCOMPARE(discs->drives.at(0).letter, QStringLiteral("d"));
        QCOMPARE(discs->drives.at(0).discs, (QList<int>{0, 1, 2}));
        QCOMPARE(discs->drives.at(0).inserted, 0);
        QCOMPARE(discs->drives.at(1).inserted, 3);

        const QString helper = d.filePath(QStringLiteral("trbdisc.exe"));
        put(helper, "MZ");
        QStringList steps;   // what happened, in order
        int rc = 0;
        DiscChangeContext ctx;
        ctx.helper = helper;
        ctx.run = [&](const QStringList &argv, const QStringList &env, QString *out) {
            if (argv.size() != 4 || argv.at(0) != spec.wineBinary || argv.at(1) != helper
                || !env.contains(QStringLiteral("WINEPREFIX=") + prefix) || !env.contains(QStringLiteral("WINEARCH=win64"))
                || !env.contains(QStringLiteral("WINEDEBUG=-all")))
                steps << QStringLiteral("bad call ") + argv.join(QLatin1Char(' '));
            const QString dir = argv.value(3);
            steps << argv.value(2) + QLatin1Char(' ')
                         + (dir == noDisc ? QStringLiteral("none") : QFileInfo(QFileInfo(dir).path()).fileName());
            if (rc != 0) {
                *out = QStringLiteral("trbdisc: the mount manager refused drive d: (error 5)");
                return rc;
            }
            point(argv.value(2), dir);
            return 0;
        };
        ctx.sleep = [&](int ms) { steps << QStringLiteral("sleep %1").arg(ms); };
        const QString slot1 = QFileInfo(slots.at(1).dir).fileName();
        const QString slot0 = QFileInfo(slots.at(0).dir).fileName();
        const QString slot2 = QFileInfo(slots.at(2).dir).fileName();
        const auto change = [&](const QString &drive, const QString &target, QString *msg) {
            steps.clear();
            QString why;
            const bool ok = changeDisc(s, drive, target, ctx, msg, &why);
            if (!ok)
                *msg = why;
            return ok;
        };
        QString msg;

        QVERIFY(change(QString(), QStringLiteral("next"), &msg));
        QCOMPARE(msg, QStringLiteral("disc 2 (b) is in drive D:"));
        QCOMPARE(steps, (QStringList{QStringLiteral("d none"), QStringLiteral("sleep 2000"), QStringLiteral("d ") + slot1}));
        QCOMPARE(sessionDiscs(s)->drives.at(0).inserted, 1);
        QVERIFY(change(QString(), QStringLiteral("previous"), &msg));
        QCOMPARE(steps.last(), QStringLiteral("d ") + slot0);
        QVERIFY(change(QString(), QStringLiteral("previous"), &msg));   // round to the last
        QCOMPARE(steps.last(), QStringLiteral("d ") + slot2);
        QVERIFY(change(QString(), QStringLiteral("next"), &msg));
        QCOMPARE(steps.last(), QStringLiteral("d ") + slot0);
        QVERIFY(change(QStringLiteral("d"), QStringLiteral("3"), &msg));
        QCOMPARE(steps.last(), QStringLiteral("d ") + slot2);

        // A disc number finds its drive; already in, nothing happens.
        QVERIFY(change(QString(), QStringLiteral("4"), &msg));
        QCOMPARE(msg, QStringLiteral("disc 4 (e) is in drive E: already"));
        QVERIFY(steps.isEmpty());

        // Eject: no pause. From an empty drive, the disc goes straight in.
        QVERIFY(change(QStringLiteral("D"), QStringLiteral("eject"), &msg));
        QCOMPARE(msg, QStringLiteral("drive D: is empty"));
        QCOMPARE(steps, QStringList{QStringLiteral("d none")});
        QCOMPARE(sessionDiscs(s)->drives.at(0).inserted, -1);
        QVERIFY(change(QString(), QStringLiteral("eject"), &msg));
        QCOMPARE(msg, QStringLiteral("drive D: is empty already"));
        QVERIFY(change(QString(), QStringLiteral("previous"), &msg));
        QCOMPARE(steps, QStringList{QStringLiteral("d ") + slot2});
        QVERIFY(change(QString(), QStringLiteral("eject"), &msg));
        QVERIFY(change(QString(), QStringLiteral("next"), &msg));
        QCOMPARE(steps, QStringList{QStringLiteral("d ") + slot0});
        QVERIFY(change(QStringLiteral("e"), QStringLiteral("next"), &msg));   // one disc: stays
        QCOMPARE(msg, QStringLiteral("disc 4 (e) is in drive E: already"));

        // Mistakes.
        QVERIFY(!change(QStringLiteral("d"), QStringLiteral("4"), &msg));
        QCOMPARE(msg, QStringLiteral("disc 4 (e) goes in another drive, not D:"));
        QVERIFY(!change(QString(), QStringLiteral("5"), &msg));
        QCOMPARE(msg, QStringLiteral("there is no disc 5 (the version has 4)"));
        QVERIFY(!change(QString(), QStringLiteral("0"), &msg));
        QVERIFY(!change(QString(), QStringLiteral("later"), &msg));
        QVERIFY(msg.contains(QLatin1String("next, previous, eject")));
        QVERIFY(!change(QStringLiteral("f"), QStringLiteral("next"), &msg));
        QCOMPARE(msg, QStringLiteral("drive F: holds none of the discs"));
        QVERIFY(steps.isEmpty());

        // Wine says no: the drive stays empty, and the reason is told.
        rc = 1;
        QVERIFY(!change(QString(), QStringLiteral("2"), &msg));
        QCOMPARE(msg, QStringLiteral("Wine did not change the disc in D:: trbdisc: the mount manager refused drive d: (error 5)"));
        QCOMPARE(steps, QStringList{QStringLiteral("d none")});
        rc = 0;

        // One change at a time.
        {
            const int fd = ::open(QFile::encodeName(discCacheRoot(g, v) + QStringLiteral("/.disc-change.lock")).constData(),
                                  O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            QVERIFY(fd >= 0);
            QCOMPARE(::flock(fd, LOCK_EX | LOCK_NB), 0);
            QVERIFY(!change(QString(), QStringLiteral("2"), &msg));
            QCOMPARE(msg, QStringLiteral("a disc is being changed already"));
            ::close(fd);
        }
        QVERIFY(change(QString(), QStringLiteral("2"), &msg));

        // Without trbdisc.exe the link alone changes.
        ctx.helper = d.filePath(QStringLiteral("missing.exe"));
        QVERIFY(change(QString(), QStringLiteral("3"), &msg));
        QVERIFY(msg.startsWith(QLatin1String("disc 3 (c) is in drive D: (trbdisc.exe is not installed")));
        QCOMPARE(steps, QStringList{QStringLiteral("sleep 2000")});
        QCOMPARE(QFile::symLinkTarget(link(QStringLiteral("d"))), slots.at(2).files);
        QVERIFY(!QFileInfo::exists(link(QStringLiteral("d")) + QStringLiteral(".new")));
        ctx.helper = helper;

        // Something else in the drive (winecfg?): the next disc is the first.
        QVERIFY(point(QStringLiteral("d"), folder));
        QCOMPARE(sessionDiscs(s)->drives.at(0).inserted, kUnknownDisc);
        QVERIFY(change(QString(), QStringLiteral("next"), &msg));
        QCOMPARE(steps.last(), QStringLiteral("d ") + slot0);

        // Only while it runs; only Wine.
        s.state = QStringLiteral("saving");
        QVERIFY(!change(QString(), QStringLiteral("next"), &msg));
        QVERIFY(msg.contains(QLatin1String("not running")));
        s.state = QStringLiteral("running");
        SessionInfo dosbox = s;
        dosbox.discs = sessionDiscsInfo(g, v, nullptr);
        dosbox.discs.insert(QStringLiteral("runner"), QStringLiteral("dosbox-x"));
        QVERIFY(!sessionDiscs(dosbox)->changeable);
        QCOMPARE(sessionDiscs(dosbox)->drives.at(0).inserted, 0);
        QString why;
        QVERIFY(!changeDisc(dosbox, QString(), QStringLiteral("next"), ctx, &msg, &why));
        QCOMPARE(why, QStringLiteral("dosbox-x reads the disc images itself; change the disc there"));
        SessionInfo none = s;
        none.discs = {};
        QVERIFY(!sessionDiscs(none));
        QVERIFY(!changeDisc(none, QString(), QStringLiteral("next"), ctx, &msg, &why));
    }

    // Under real Wine: the game sees the label and files of the new disc,
    // and an empty drive in between, while one wineserver runs throughout
    // (the mount manager keeps a drive's label from when it was defined).
    void wineSeesTheDiscChange()
    {
#ifndef TREBUCKET_HAVE_CDAUDIO
        QSKIP("built without TREBUCKET_CDAUDIO");
#else
        const QString wine = QStandardPaths::findExecutable(QStringLiteral("wine"));
        const QString wineserver = QStandardPaths::findExecutable(QStringLiteral("wineserver"));
        if (wine.isEmpty() || wineserver.isEmpty())
            QSKIP("no wine");
        const QString mcicheck =
            QFileInfo(cdAudioDriver(QStringLiteral("i386"))).absolutePath() + QStringLiteral("/../mcicheck.exe");
        QVERIFY(QFileInfo(wineHelper(QStringLiteral("i386"), QStringLiteral("trbdisc.exe"))).isFile());

        QTemporaryDir d;
        const QString folder = d.filePath(QStringLiteral("game"));
        const QString prefix = d.filePath(QStringLiteral("prefix"));
        put(folder + QStringLiteral("/one.iso"), isoOf({{QStringLiteral("ONE.TXT"), "1"}}, "FIRST"));
        put(folder + QStringLiteral("/two.iso"), isoOf({{QStringLiteral("TWO.TXT"), "2"}}, "SECOND"));
        const Game g = gameOf(folder, QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","source":{"type":"folder","path":"."},
             "wine":{"prefix":"%1"},"discs":[{"image":"one.iso"},{"image":"two.iso"}]})")
                                          .arg(prefix));
        const Version v = *g.version(QStringLiteral("main"));
        QStringList warns;
        QString err;
        DiscPrepareContext dctx;
        dctx.files = true;
        QVERIFY2(prepareDiscs(g, v, dctx, &warns, &err), qPrintable(err));

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("WINEPREFIX"), prefix);
        env.insert(QStringLiteral("WINEDEBUG"), QStringLiteral("-all"));
        env.insert(QStringLiteral("WINEDLLOVERRIDES"), QStringLiteral("mscoree,mshtml="));
        const auto run = [&](const QStringList &argv, const EnvList &extra = {}) -> QString {
            QProcess p;
            QProcessEnvironment e = env;
            for (const auto &kv : extra)
                e.insert(kv.first, kv.second);
            p.setProcessEnvironment(e);
            p.setProcessChannelMode(QProcess::MergedChannels);
            p.start(argv.first(), argv.mid(1));
            if (!p.waitForFinished(180000)) {
                p.kill();
                p.waitForFinished();
                return QStringLiteral("timeout");
            }
            return QString::fromUtf8(p.readAll()).remove(QLatin1Char('\r')).trimmed();
        };

        LaunchSpec s = buildLaunchSpec(g, v, folder);
        s.winePrefix = prefix;
        s.wineBinary = wine;
        s.wineserver = wineserver;
        s.env << EnvList::value_type{QStringLiteral("WINEDLLOVERRIDES"), QStringLiteral("mscoree,mshtml=")};
        WinePrepareContext ctx;
        ctx.game = &g;
        ctx.version = &v;
        ctx.spec = &s;
        ctx.run = [&](const QStringList &argv, const EnvList &extra, QString *out) {
            QProcess p;
            QProcessEnvironment e = env;
            for (const auto &kv : extra)
                e.insert(kv.first, kv.second);
            p.setProcessEnvironment(e);
            p.start(argv.first(), argv.mid(1));
            p.waitForFinished(180000);
            *out = QString::fromUtf8(p.readAll());
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        ctx.status = [](const QString &) {};
        ctx.log = [](const QString &) {};
        QVERIFY2(prepareWinePrefix(ctx, &warns, &err), qPrintable(err));

        // One wineserver for the whole session, as while a game runs.
        QProcess server;
        server.setProcessEnvironment(env);
        server.start(wineserver, {QStringLiteral("-f"), QStringLiteral("-p")});
        QVERIFY(server.waitForStarted());
        const auto look = [&] {
            return run({wine, mcicheck, QStringLiteral("@volume"), QStringLiteral("D:\\"), QStringLiteral("@exists"),
                        QStringLiteral("D:\\ONE.TXT"), QStringLiteral("@exists"), QStringLiteral("D:\\TWO.TXT")});
        };
        const auto lines = [](const QString &out) {
            QStringList l;
            for (const QString &x : out.split(QLatin1Char('\n')))
                if (x.startsWith(QLatin1Char('@')))
                    l << x;
            return l;
        };
        const QStringList first = lines(look());
        QCOMPARE(first.value(0).section(QLatin1Char(' '), 0, 3), QStringLiteral("@volume D:\\ => FIRST"));
        QCOMPARE(first.value(1), QStringLiteral("@exists D:\\ONE.TXT => 1"));
        QVERIFY(first.value(2).startsWith(QLatin1String("@exists D:\\TWO.TXT => 0")));

        SessionInfo session;
        session.state = QStringLiteral("running");
        session.discs = sessionDiscsInfo(g, v, &s);
        DiscChangeContext dc;
        QStringList empty;
        dc.sleep = [&](int) {
            QThread::msleep(1100);   // ntdll keeps a drive's info for a second
            empty = lines(look());
        };
        QString done;
        QVERIFY2(changeDisc(session, QString(), QStringLiteral("next"), dc, &done, &err), qPrintable(err));
        QCOMPARE(done, QStringLiteral("disc 2 (two) is in drive D:"));
        QThread::msleep(1100);
        const QStringList second = lines(look());
        run({wineserver, QStringLiteral("-k")});
        server.waitForFinished();

        // Empty: no label, no files.
        QVERIFY2(!empty.value(0).contains(QLatin1String("FIRST")), qPrintable(empty.join(QLatin1Char('\n'))));
        QVERIFY(empty.value(1).startsWith(QLatin1String("@exists D:\\ONE.TXT => 0")));
        QVERIFY(empty.value(2).startsWith(QLatin1String("@exists D:\\TWO.TXT => 0")));
        QCOMPARE(second.value(0).section(QLatin1Char(' '), 0, 3), QStringLiteral("@volume D:\\ => SECOND"));
        QVERIFY(second.value(1).startsWith(QLatin1String("@exists D:\\ONE.TXT => 0")));
        QCOMPARE(second.value(2), QStringLiteral("@exists D:\\TWO.TXT => 1"));
#endif
    }

    void cdDescriptorPaths()
    {
        DiscToc toc;
        toc.leadout = 900;
        DiscTrack t;
        t.number = 1;
        t.file = QStringLiteral("/games/Ä b/cd.bin");
        t.sectors = 300;
        t.offset = 0;
        toc.tracks << t;
        t.number = 2;
        t.audio = true;
        t.lba = 450;
        t.sectors = 450;
        t.offset = 300 * 2352;
        toc.tracks << t;
        QString why;
        const auto cd = cdDescriptor(toc, &why);
        QVERIFY(cd);
        QCOMPARE(*cd, QByteArray("trebucket-cd 1\nleadout 900\n"
                                 "track 1 data 0 300 2352 0 /games/\xc3\x84 b/cd.bin\n"
                                 "track 2 audio 450 450 2352 705600 /games/\xc3\x84 b/cd.bin\n"));
        QVERIFY(cdDescriptorHasAudio(*cd));
        QVERIFY(!cdDescriptorHasAudio("trebucket-cd 1\nleadout 9\ntrack 1 data 0 9 2048 0 /audio x\n"));
        // Windows reads a backslash as a separator; a newline ends the line.
        for (const char *bad : {"/a\\b/cd.bin", "/a\nb/cd.bin", "cd.bin"}) {
            toc.tracks[1].file = QString::fromUtf8(bad);
            QVERIFY(!cdDescriptor(toc, &why));
            QVERIFY(why.contains(QLatin1String("track 2")));
        }
    }

    void checks()
    {
        QTemporaryDir d;
        const QString folder = d.filePath(QStringLiteral("game"));
        put(folder + QStringLiteral("/ok.iso"), isoOf({{QStringLiteral("A.TXT"), "a"}}, "OK"));
        put(folder + QStringLiteral("/lost.cue"), "FILE \"LOST.BIN\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
        put(folder + QStringLiteral("/case.cue"), kCue);
        put(folder + QStringLiteral("/game.bin"), rawOf(isoOf({{QStringLiteral("A.TXT"), "a"}}, "CASE")));
        writeZip(folder + QStringLiteral("/discs.zip"), {{QStringLiteral("x/Game.cue"), kCue}});
        const QJsonObject doc = QJsonDocument::fromJson(docOf(QStringLiteral(R"(
            {"id":"main","runner":"wine","executable":"x.exe","source":{"type":"folder","path":"."},
             "wine":{"drives":{"E":{"path":"."}}},
             "discs":[{"image":"ok.iso","drive":"c"},
                      {"image":"ok.iso","drive":"e"},
                      {"image":"ok.iso","inserted":true},
                      {"image":"case.cue","inserted":true},
                      {"image":"lost.cue"},
                      {"archive":"discs.zip","image":"X/GAME.CUE"},
                      {"archive":"discs.zip","image":"x/nope.cue"},
                      {"archive":"gone.zip","image":"a.iso"},
                      {"archive":"discs.zip","image":"../a.iso"},
                      {"image":"ok.iso","encoding":"CP866"},
                      {"image":"readme.txt","drive":"f"}]},
            {"id":"other","runner":"native","executable":"./x","source":{"type":"folder","path":"."},
             "keepDataTrackCache":false})"))
                                                              .toUtf8())
                                  .object();
        ValidateOptions o;
        o.checkPrograms = false;
        QCOMPARE(issuesOf(validateDocument(doc, folder, o), QStringLiteral("disc|keepDataTrackCache")),
                 (QStringList{QStringLiteral("E versions.main.discs.0.drive"),
                              QStringLiteral("E versions.main.discs.1.drive"),
                              QStringLiteral("E versions.main.discs.10.image"),
                              QStringLiteral("E versions.main.discs.3.inserted"),
                              QStringLiteral("E versions.main.discs.4.image"),
                              QStringLiteral("E versions.main.discs.6.image"),
                              QStringLiteral("E versions.main.discs.7.archive"),
                              QStringLiteral("E versions.main.discs.8.image"),
                              QStringLiteral("W versions.main.discs.10.image"),
                              QStringLiteral("W versions.main.discs.9.encoding"),
                              QStringLiteral("W versions.other.keepDataTrackCache")}));

        // Without the files, only what the entry says.
        o.checkFiles = false;
        QCOMPARE(issuesOf(validateDocument(doc, folder, o), QStringLiteral("disc|keepDataTrackCache")),
                 (QStringList{QStringLiteral("E versions.main.discs.0.drive"),
                              QStringLiteral("E versions.main.discs.1.drive"),
                              QStringLiteral("E versions.main.discs.3.inserted"),
                              QStringLiteral("E versions.main.discs.8.image"),
                              QStringLiteral("W versions.main.discs.10.image"),
                              QStringLiteral("W versions.main.discs.9.encoding"),
                              QStringLiteral("W versions.other.keepDataTrackCache")}));

        // The schema: a drive is one letter.
        QJsonObject bad = doc;
        QJsonArray versions = bad.value(QLatin1String("versions")).toArray();
        QJsonObject main = versions.at(0).toObject();
        main.insert(QStringLiteral("discs"), QJsonArray{QJsonObject{{QStringLiteral("image"), QStringLiteral("ok.iso")},
                                                                     {QStringLiteral("drive"), QStringLiteral("dd")}}});
        versions.replace(0, main);
        bad.insert(QStringLiteral("versions"), versions);
        QVERIFY(issuesOf(validateDocument(bad, folder, o), QStringLiteral("discs.0.drive")).contains(
            QStringLiteral("E versions.main.discs.0.drive")));
    }
};

QTEST_GUILESS_MAIN(TestDiscs)
#include "test_discs.moc"
