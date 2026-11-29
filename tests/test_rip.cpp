// SPDX-License-Identifier: EUPL-1.2
// Ripping: cdrdao's table to a .cue, byte order, whipper's audio, names.

#include "core/disc.h"
#include "core/rip.h"

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>

using namespace tb;

namespace {

void put(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(data);
}

// An ISO 9660 image as libarchive writes one: name -> contents, folders by
// a / in the name.
QByteArray isoOf(const QList<std::pair<QByteArray, QByteArray>> &entries)
{
    QTemporaryDir d;
    const QByteArray path = QFile::encodeName(d.filePath(QStringLiteral("x.iso")));
    archive *a = archive_write_new();
    archive_write_set_format_iso9660(a);
    archive_write_open_filename(a, path.constData());
    for (const auto &e : entries) {
        archive_entry *en = archive_entry_new();
        archive_entry_set_pathname(en, e.first.constData());
        archive_entry_set_filetype(en, AE_IFREG);
        archive_entry_set_perm(en, 0644);
        archive_entry_set_size(en, e.second.size());
        archive_write_header(a, en);
        archive_write_data(a, e.second.constData(), size_t(e.second.size()));
        archive_entry_free(en);
    }
    archive_write_close(a);
    archive_write_free(a);
    QFile f(QFile::decodeName(path));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray get(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray noise(qint64 sectors, quint32 seed)
{
    QRandomGenerator g(seed);
    QByteArray b(sectors * 2352, '\0');
    for (char &c : b)
        c = char(g.bounded(256));
    return b;
}

QByteArray swapped(QByteArray b)
{
    for (qsizetype i = 0; i + 1 < b.size(); i += 2)
        std::swap(b[i], b[i + 1]);
    return b;
}

// Raw sectors of data that only need to look like MODE1.
QByteArray dataSectors(qint64 n)
{
    QByteArray out;
    for (qint64 i = 0; i < n; ++i) {
        QByteArray s(2352, char(i % 251));
        s.replace(0, 12, QByteArray("\x00\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x00", 12));
        s[15] = 1;
        out += s;
    }
    return out;
}

// A mixed-mode disc as cdrdao read-cd --read-raw describes it: data, a
// two-second post-gap, an audio track with a two-second pre-gap it did not
// read, and one whose pre-gap is in the file.
const QByteArray kToc = "CD_ROM\n\n"
                        "// Track 1\n"
                        "TRACK MODE1_RAW\n"
                        "NO COPY\n"
                        "DATAFILE \"/tmp/x/disc.bin\" 00:00:40 // length in bytes: 94080\n"
                        "ZERO MODE1_RAW 00:02:00\n\n"
                        "// Track 2\n"
                        "TRACK AUDIO\n"
                        "NO COPY\n"
                        "NO PRE_EMPHASIS\n"
                        "TWO_CHANNEL_AUDIO\n"
                        "CD_TEXT {\n  LANGUAGE 0 {\n    TITLE \"a \\\"quoted\\\" { title\"\n  }\n}\n"
                        "SILENCE 00:02:00\n"
                        "FILE \"/tmp/x/disc.bin\" #94080 0 00:01:25\n"
                        "START 00:02:00\n\n"
                        "// Track 3\n"
                        "TRACK AUDIO\n"
                        "ISRC \"USABC0000001\"\n"
                        "FILE \"/tmp/x/disc.bin\" #329280 0 00:01:05\n"
                        "START 00:00:30\n"
                        "INDEX 00:00:20\n";

} // namespace

class TestRip : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

private Q_SLOTS:
    void cdrdaoTable()
    {
        QString why;
        const auto t = parseCdrdaoToc(kToc, &why);
        QVERIFY2(t, qPrintable(why));
        QCOMPARE(t->dataFile, QStringLiteral("/tmp/x/disc.bin"));
        QCOMPARE(t->tracks.size(), 3);
        const CdrdaoTrack &a = t->tracks.at(0), &b = t->tracks.at(1), &c = t->tracks.at(2);
        QVERIFY(!a.audio && b.audio && c.audio);
        QCOMPARE(a.fileSectors, 40);
        QCOMPARE(a.zeroPostgap, 150);
        QCOMPARE(a.lba, 0);
        QCOMPARE(b.zeroPregap, 150);
        QCOMPARE(b.filePregap, 0);
        QCOMPARE(b.fileOffset, 94080);
        QCOMPARE(b.fileSectors, 100);
        QCOMPARE(b.lba, 40 + 150 + 150);
        QCOMPARE(c.filePregap, 30);
        QCOMPARE(c.fileSectors, 80);
        QCOMPARE(c.lba, 340 + 100 + 30);
        QCOMPARE(c.indexes, QList<qint64>{20});
        QCOMPARE(t->leadout, 340 + 100 + 80);

        // Samples and bytes count too.
        const auto t2 = parseCdrdaoToc("TRACK AUDIO\nFILE \"d.bin\" 0 58800\nTRACK MODE1_RAW\nDATAFILE \"d.bin\" #235200 4704\n", &why);
        QVERIFY2(t2, qPrintable(why));
        QCOMPARE(t2->tracks.at(0).fileSectors, 100);
        QCOMPARE(t2->tracks.at(1).fileSectors, 2);

        const auto bad = [](const QByteArray &toc, const char *want) {
            QString w;
            QVERIFY2(!parseCdrdaoToc(toc, &w), want);
            QVERIFY2(w.contains(QLatin1String(want)), qPrintable(w));
        };
        bad("TRACK MODE1\nDATAFILE \"d\" 00:00:10\n", "only AUDIO");
        bad("TRACK AUDIO RW\nFILE \"d\" 0 00:00:10\n", "sub-channel");
        bad("TRACK AUDIO\nFILE \"d\" 0 00:00:10\nSILENCE 00:00:10\nFILE \"d\" #23520 0 00:00:10\n", "between parts");
        bad("TRACK AUDIO\nFILE \"d\" 0 00:00:10\nTRACK AUDIO\nFILE \"e\" 0 00:00:10\n", "second file");
        bad("TRACK AUDIO\nFILE \"d\" 0 00:00:10\nTRACK AUDIO\nFILE \"d\" #47040 0 00:00:10\n", "does not follow");
        bad("TRACK AUDIO\nFILE \"d\" 0 1000\n", "whole sectors");
        bad("TRACK AUDIO\nFILE \"d\" 0 00:00:10\nSTART 00:00:10\n", "past its file data");
        bad("TRACK AUDIO\nSILENCE 00:00:10\nFILE \"d\" 0 00:00:10\nSTART 00:00:05\n", "after its INDEX 01");
        bad("FILE \"d\" 0 00:00:10\n", "before the first TRACK");
        bad("TRACK AUDIO\nFILE \"d 0 00:00:10\n", "does not end");
        bad("TRACK AUDIO\nFIFO \"d\" 100\n", "not understood");
        bad("CD_ROM\n", "no tracks");
    }

    // The .cue written for the table reads back to the same disc, with the
    // audio in a .cue's byte order.
    void cueAndByteOrder()
    {
        QString why;
        const auto t = parseCdrdaoToc(kToc, &why);
        QVERIFY(t);
        const QByteArray data = dataSectors(40), a2 = noise(100, 2), a3 = noise(80, 3);
        const QString bin = m_dir.filePath(QStringLiteral("cue/disc.bin"));
        put(bin, data + swapped(a2) + swapped(a3));
        QVERIFY2(swapAudioBytes(bin, *t, &why), qPrintable(why));
        QCOMPARE(get(bin), data + a2 + a3);

        const QByteArray cue = ripCueText(*t, QStringLiteral("disc.bin"));
        QCOMPARE(cue, QByteArray("FILE \"disc.bin\" BINARY\r\n"
                                 "  TRACK 01 MODE1/2352\r\n"
                                 "    INDEX 01 00:00:00\r\n"
                                 "    POSTGAP 00:02:00\r\n"
                                 "  TRACK 02 AUDIO\r\n"
                                 "    PREGAP 00:02:00\r\n"
                                 "    INDEX 01 00:00:40\r\n"
                                 "  TRACK 03 AUDIO\r\n"
                                 "    INDEX 00 00:01:65\r\n"
                                 "    INDEX 01 00:02:20\r\n"
                                 "    INDEX 02 00:02:40\r\n"));
        put(m_dir.filePath(QStringLiteral("cue/disc.cue")), cue);
        const auto toc = discToc(m_dir.filePath(QStringLiteral("cue/disc.cue")), &why);
        QVERIFY2(toc, qPrintable(why));
        DriveToc drive;
        for (const CdrdaoTrack &c : t->tracks)
            drive.tracks.append({c.number, c.audio, c.lba});
        drive.leadout = t->leadout;
        QCOMPARE(tocMismatch(drive, *toc), QString());

        DriveToc other = drive;
        other.tracks[2].lba += 2;
        QVERIFY(tocMismatch(other, *toc).contains(QLatin1String("track 3 starts at sector")));
        other = drive;
        other.leadout += 1;
        QVERIFY(tocMismatch(other, *toc).contains(QLatin1String("ends at sector")));
        other = drive;
        other.tracks.removeLast();
        QVERIFY(tocMismatch(other, *toc).contains(QLatin1String("2 tracks")));
        other = drive;
        other.tracks[1].audio = false;
        QVERIFY(tocMismatch(other, *toc).contains(QLatin1String("data on the disc")));
    }

    void whipperConf()
    {
        const QString conf = m_dir.filePath(QStringLiteral("whipper.conf"));
        put(conf, "[main]\npath_filter_fat = True\n\n"
                  "[drive:OTHER%3AMODEL%3A1.0]\nread_offset = 6\n\n"
                  "[drive:MATSHITA%3ADVD-RAM%20UJ890AS%20%3A1.00]\n"
                  "vendor = MATSHITA\nmodel = DVD-RAM UJ890AS \nrelease = 1.00\n"
                  "defeats_cache = True\nread_offset = 102\n");
        OpticalDrive d{QStringLiteral("/dev/sr0"), QStringLiteral("MATSHITA"), QStringLiteral("DVD-RAM UJ890AS"),
                       QStringLiteral("1.00")};
        QCOMPARE(whipperReadOffset(d, conf), std::optional<int>(102));
        d.revision = QStringLiteral("1.01");
        QCOMPARE(whipperReadOffset(d, conf), std::nullopt);
        OpticalDrive o{QStringLiteral("/dev/sr1"), QStringLiteral("OTHER"), QStringLiteral("MODEL"), QStringLiteral("1.0")};
        QCOMPARE(whipperReadOffset(o, conf), std::optional<int>(6));
        QCOMPARE(whipperReadOffset(o, m_dir.filePath(QStringLiteral("none.conf"))), std::nullopt);
        QCOMPARE(d.name(), QStringLiteral("MATSHITA DVD-RAM UJ890AS (/dev/sr0)"));

        qputenv("XDG_CONFIG_HOME", "/somewhere");
        QCOMPARE(whipperConfPath(), QStringLiteral("/somewhere/whipper/whipper.conf"));
        qunsetenv("XDG_CONFIG_HOME");
        QCOMPARE(whipperConfPath(), QDir::homePath() + QStringLiteral("/.config/whipper/whipper.conf"));

        const QList<OpticalDrive> list{d, o};
        QCOMPARE(driveFor(QStringLiteral("/dev/sr1"), list)->model, QStringLiteral("MODEL"));
        QCOMPARE(driveFor(QStringLiteral("/dev/sr2"), list), std::nullopt);
    }

    // whipper's tracks replace cdrdao's audio when they are as long as the
    // disc says; a track's file runs on into the next one's pre-gap.
    void whipperSplice()
    {
        const QString flac = QStandardPaths::findExecutable(QStringLiteral("flac"));
        if (flac.isEmpty())
            QSKIP("flac is not installed");
        QString why;
        const auto t = parseCdrdaoToc(kToc, &why);
        QVERIFY(t);
        const QByteArray data = dataSectors(40), a2 = noise(100, 2), a3 = noise(80, 3);
        const QString dir = m_dir.filePath(QStringLiteral("splice"));
        const QString bin = dir + QStringLiteral("/disc.bin");
        put(bin, data + a2 + a3);
        DriveToc drive;
        for (const CdrdaoTrack &c : t->tracks)
            drive.tracks.append({c.number, c.audio, c.lba});
        drive.leadout = t->leadout;

        const auto encode = [&](const QByteArray &pcm, const QString &name) {
            put(dir + QStringLiteral("/w/in.raw"), pcm);
            QProcess p;
            p.start(flac, {QStringLiteral("-s"), QStringLiteral("-f"), QStringLiteral("--force-raw-format"),
                           QStringLiteral("--endian=little"), QStringLiteral("--sign=signed"), QStringLiteral("--channels=2"),
                           QStringLiteral("--bps=16"), QStringLiteral("--sample-rate=44100"), QStringLiteral("-o"),
                           dir + QStringLiteral("/w/") + name, dir + QStringLiteral("/w/in.raw")});
            QVERIFY(p.waitForFinished(60000));
            QCOMPARE(p.exitCode(), 0);
            QFile::remove(dir + QStringLiteral("/w/in.raw"));
        };
        // Track 2's file: its 100 sectors and track 3's 30 sectors of pre-gap.
        const QByteArray w2 = noise(130, 20);
        encode(w2, QStringLiteral("track02.flac"));
        // Track 3's is a sector short: not taken.
        encode(noise(49, 30), QStringLiteral("track03.flac"));

        QStringList notes;
        QVERIFY2(spliceWhipperAudio(bin, *t, drive, dir + QStringLiteral("/w"), flac, &notes, &why), qPrintable(why));
        QCOMPARE(notes.size(), 2);
        QCOMPARE(notes.at(0), QStringLiteral("track 2: whipper's audio"));
        QVERIFY2(notes.at(1).contains(QLatin1String("track 3")) && notes.at(1).contains(QLatin1String("kept")),
                 qPrintable(notes.at(1)));
        QCOMPARE(get(bin), data + w2.left(100 * 2352) + w2.mid(100 * 2352) + a3.mid(30 * 2352));
        QVERIFY(!QFile::exists(dir + QStringLiteral("/w/splice.raw")));

        // No file at all, or one flac cannot read: cdrdao's audio stays.
        QFile::remove(dir + QStringLiteral("/w/track02.flac"));
        put(dir + QStringLiteral("/w/track3.flac"), "not flac");
        QFile::remove(dir + QStringLiteral("/w/track03.flac"));
        notes.clear();
        put(bin, data + a2 + a3);
        QVERIFY(spliceWhipperAudio(bin, *t, drive, dir + QStringLiteral("/w"), flac, &notes, &why));
        QCOMPARE(notes.size(), 2);
        QVERIFY(notes.at(0).contains(QLatin1String("no file")));
        QVERIFY2(notes.at(1).contains(QLatin1String("could not decode")), qPrintable(notes.at(1)));
        QCOMPARE(get(bin), data + a2 + a3);
    }

    void helperOutput()
    {
        // Lines end at \n or \r, arrive in pieces, and are made printable.
        OutputLines o;
        QCOMPARE(o.take("one\ntw"), QStringList{QStringLiteral("one")});
        QCOMPARE(o.take("o\r\r  three  \x1b[0m\n"), QStringList({QStringLiteral("two"), QStringLiteral("three  \\x1b[0m")}));
        QCOMPARE(o.take("four"), QStringList());
        QCOMPARE(o.finish(), QStringList{QStringLiteral("four")});
        QCOMPARE(o.finish(), QStringList());

        CdrdaoWatch c;
        QCOMPARE(c.feed(QStringLiteral("Using driver: Generic SCSI-3/MMC - Version 2.0 (options 0x0010)")), QString());
        QCOMPARE(c.feed(QStringLiteral("Copying data track 1 (MODE1_RAW): start 00:00:00, length 25:26:61 to \"/x/disc.bin\"...")),
                 QStringLiteral("cdrdao: Copying data track 1 (MODE1_RAW): start 00:00:00, length 25:26:61"));
        QCOMPARE(c.feed(QStringLiteral("00:12:00")), QString());
        QCOMPARE(c.summary(std::nullopt), QString());
        QVERIFY(c.feed(QStringLiteral("Found L-EC error at sector 817 - ignored.")).contains(QLatin1String("first at sector 817")));
        for (int i = 2; i < 500; ++i)
            QCOMPARE(c.feed(QStringLiteral("Found L-EC error at sector %1 - ignored.").arg(817 + i)), QString());
        QCOMPARE(c.feed(QStringLiteral("Found L-EC error at sector 2000 - ignored.")),
                 QStringLiteral("cdrdao: 500 sectors could not be read so far, the last at sector 2000"));
        QCOMPARE(c.errors(), 500);
        QVERIFY(c.summary(std::nullopt).startsWith(QLatin1String("cdrdao: 500 sectors could not be read and hold stand-ins")));
        QCOMPARE(c.errorSectors().size(), 500);
        QVERIFY(CdrdaoWatch(true).feed(QStringLiteral("Found L-EC error at sector 817 - ignored."))
                    .contains(QLatin1String("sector 817 cannot be read, as SafeDisc made it")));
        QCOMPARE(c.feed(QStringLiteral("ERROR: Cannot read sector 3000")), QStringLiteral("cdrdao: ERROR: Cannot read sector 3000"));

        // whipper: its log, its progress; the data track is not its.
        WhipperWatch w(2);
        QCOMPARE(w.fraction(), 0.0);
        QCOMPARE(w.feed(QStringLiteral("Reading table of contents ... 50 %")), QString());
        QCOMPARE(w.feed(QStringLiteral("INFO:whipper.command.cd:checking device /dev/sr0")), QString());
        QCOMPARE(w.feed(QStringLiteral("DEBUG:whipper.common.program:AccurateRip whatever")), QString());
        QCOMPARE(w.feed(QStringLiteral("INFO:whipper.common.program:0 AccurateRip response(s) found")),
                 QStringLiteral("whipper: AccurateRip does not know this disc, so each track is checked only by "
                                "reading it twice"));
        // A first try shows in the progress, not as a line.
        QCOMPARE(w.feed(QStringLiteral("INFO:whipper.command.cd:ripping track 2 of 3: track02.flac")), QString());
        QCOMPARE(w.feed(QStringLiteral("Reading track (1 of 4) ...  50 %")), QString());
        QCOMPARE(w.fraction(), 0.125);
        QCOMPARE(w.feed(QStringLiteral("Verifying track (3 of 4) ... 100 %")), QString());
        QCOMPARE(w.fraction(), 0.5);
        QCOMPARE(w.feed(QStringLiteral("Rip quality: 99.80%")),
                 QStringLiteral("whipper: track 2, rip quality 99.80%: the drive read parts of it more than once"));
        QCOMPARE(w.feed(QStringLiteral("Peak level: 0.977")), QString());
        QCOMPARE(w.feed(QStringLiteral("INFO:whipper.command.cd:ripping track 3 of 3 (try 2): track03.flac")),
                 QStringLiteral("whipper: ripping track 3 of 3 (try 2)"));
        QCOMPARE(w.fraction(), 0.5);
        QCOMPARE(w.feed(QStringLiteral("WARNING:whipper.command.cd:AccurateRip entry not found")), QString());
        QCOMPARE(w.feed(QStringLiteral("track  3: rip NOT accurate (not found)  v1 [x], v2 [y], DB [notfound]")),
                 QStringLiteral("whipper: track  3: rip NOT accurate (not found)  v1 [x], v2 [y], DB [notfound]"));
        QCOMPARE(w.feed(QStringLiteral("Verifying track (3 of 4) ... 100 %")), QString());
        QCOMPARE(w.fraction(), 1.0);

        // As a real rip of a disc AccurateRip lacks came: each quality line
        // after the next track has started, and what does not bear on the
        // audio left out.
        WhipperWatch r(2);
        const QStringList said = {
            QStringLiteral("WARNING:whipper.program.utils:command 'eject -t /dev/sr0' returned with exit code '1'"),
            QStringLiteral("WARNING:whipper.common.program:release not found: (NotFoundException(ResponseError()),)"),
            QStringLiteral("WARNING:whipper.common.program:continuing without metadata"),
            QStringLiteral("WARNING:whipper.command.cd:skipping data track 1, not implemented"),
            QStringLiteral("INFO:whipper.command.cd:ripping track 2 of 3: track02.flac"),
            QStringLiteral("INFO:whipper.command.cd:CRCs match for track 2"),
            QStringLiteral("INFO:whipper.command.cd:ripping track 3 of 3: track03.flac"),
            QStringLiteral("Rip quality: 98.00%"),
            QStringLiteral("INFO:whipper.command.cd:CRCs match for track 3"),
            QStringLiteral("Rip quality: 100.00%"),
            QStringLiteral("WARNING:whipper.common.accurip:error retrieving AccurateRip entry: HTTP Error 404: Not Found"),
            QStringLiteral("WARNING:whipper.common.accurip:entry not found in AccurateRip database"),
            QStringLiteral("WARNING:whipper.command.cd:AccurateRip entry not found"),
            QStringLiteral("ERROR:whipper.common.accurip:no track AR CRC on non-HTOA track 2"),
            QStringLiteral("track  2: unknown          (error)"),
            QStringLiteral("ERROR:whipper.common.accurip:no track AR CRC on non-HTOA track 3"),
            QStringLiteral("track  3: unknown          (error)"),
        };
        QStringList shown;
        for (const QString &l : said)
            if (const QString t = r.feed(l); !t.isEmpty())
                shown << t;
        QCOMPARE(shown, QStringList({
                            QStringLiteral("whipper: track 2 read twice, the reads match"),
                            QStringLiteral("whipper: track 2, rip quality 98.00%: the drive read parts of it more than once"),
                            QStringLiteral("whipper: track 3 read twice, the reads match"),
                            QStringLiteral("whipper: AccurateRip does not know this disc, so each track is checked only "
                                           "by reading it twice"),
                        }));
        // Before AccurateRip is known to lack the disc, a missing CRC still shows.
        QCOMPARE(WhipperWatch(2).feed(QStringLiteral("ERROR:whipper.common.accurip:no track AR CRC on non-HTOA track 2")),
                 QStringLiteral("whipper: no track AR CRC on non-HTOA track 2"));

        CdrdaoWatch q;
        QVERIFY(q.feed(QStringLiteral("Found 59 Q sub-channels with CRC errors."))
                    .startsWith(QLatin1String("cdrdao: 59 of the disc's position marks (Q subchannel) failed")));
    }

    // The extents of a file system, and which of them read errors hit.
    void isoFiles()
    {
        const QByteArray big(5000, 'v');
        const QByteArray iso = isoOf({{"00000001.TMP", "sd"}, {"ANIMS/MAGIC7.VID", big}, {"AUTORUN.INF", "[autorun]"}});
        QVERIFY(!iso.isEmpty());
        int reads = 0;
        QString why;
        const auto ext = isoExtents([&](qint64 lba, QByteArray *b) {
            ++reads;
            *b = iso.mid(lba * 2048, 2048);
            return b->size() == 2048;
        }, &why);
        QVERIFY2(ext, qPrintable(why));
        QHash<QString, IsoExtent> by;
        for (const IsoExtent &e : *ext)
            by.insert(e.path, e);
        for (const char *p : {"/", "/ANIMS/", "/ANIMS/MAGIC7.VID", "/AUTORUN.INF", "/00000001.TMP", "(volume descriptors)",
                              "(path tables)"})
            QVERIFY2(by.contains(QLatin1String(p)), p);
        QCOMPARE(by.value("/ANIMS/MAGIC7.VID").sectors, 3);
        QCOMPARE(iso.mid(by.value("/ANIMS/MAGIC7.VID").lba * 2048, 5000), big);
        QCOMPARE(by.value("(volume descriptors)").lba, 16);
        QVERIFY(hasSafeDisc(*ext));
        QVERIFY(!hasSafeDisc({{QStringLiteral("/SETUP.EXE"), 30, 1}}));

        const qint64 vid = by.value("/ANIMS/MAGIC7.VID").lba;
        ErrorPlaces p = errorPlaces(*ext, {3, 5, 3});
        QCOMPARE(p.inExtents, 0);
        QVERIFY(p.paths.isEmpty());
        p = errorPlaces(*ext, {vid + 2, 4, vid});
        QCOMPARE(p.paths, QStringList{"/ANIMS/MAGIC7.VID"});
        QCOMPARE(p.inExtents, 2);

        // An unreadable directory sector, and a folder that holds itself.
        const qint64 root = by.value("/").lba;
        QVERIFY(!isoExtents([&](qint64 lba, QByteArray *b) {
            *b = lba == root ? QByteArray() : iso.mid(lba * 2048, 2048);
            return !b->isEmpty();
        }, &why));
        QVERIFY2(why.contains(QString::number(root)), qPrintable(why));
        QByteArray loop = iso;
        const qint64 anims = by.value("/ANIMS/").lba;
        // ANIMS's own "." record is first; its parent ".." is second. Point
        // the parent at ANIMS itself: the walk must still end.
        const int parentAt = uchar(loop[int(anims * 2048)]);
        for (int i = 0; i < 4; ++i)
            loop[int(anims * 2048 + parentAt + 2 + i)] = char(anims >> (8 * i));
        QVERIFY(isoExtents([&](qint64 lba, QByteArray *b) {
            *b = loop.mid(lba * 2048, 2048);
            return b->size() == 2048;
        }, &why));
        // A broken record.
        QByteArray broken = iso;
        const int dot = uchar(iso[int(root * 2048)]);
        const int third = int(root * 2048) + dot + uchar(iso[int(root * 2048) + dot]);   // after "." and ".."
        broken[third] = char(200);
        broken[third + 32] = char(250);
        QVERIFY(!isoExtents([&](qint64 lba, QByteArray *b) {
            *b = broken.mid(lba * 2048, 2048);
            return b->size() == 2048;
        }, &why));
    }

    void baseNames()
    {
        QCOMPARE(ripBaseName(QStringLiteral("GAME CD2")), QStringLiteral("GAME_CD2"));
        QCOMPARE(ripBaseName(QStringLiteral("  ../Ölü: disc ")), QStringLiteral("l_disc"));
        QCOMPARE(ripBaseName(QStringLiteral("a   b")), QStringLiteral("a_b"));
        QCOMPARE(ripBaseName(QStringLiteral("...")), QStringLiteral("disc"));
        QCOMPARE(ripBaseName(QString()), QStringLiteral("disc"));
        QCOMPARE(ripBaseName(QString(100, QLatin1Char('x'))).size(), 64);
    }
};

QTEST_GUILESS_MAIN(TestRip)
#include "test_rip.moc"
