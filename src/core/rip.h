// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "disc.h"

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// Ripping a CD to an image. A disc with only a data track becomes an .iso,
// read here. One with audio becomes a .bin with a .cue: cdrdao reads every
// sector raw, and when whipper is set up for the drive (its read offset in
// whipper.conf) it reads the audio again, offset-corrected, and its tracks
// replace cdrdao's in the .bin.
namespace tb {

struct OpticalDrive {
    QString device;                  // /dev/sr0
    QString vendor, model, revision; // as the drive tells them, trimmed
    // "MATSHITA DVD-RAM UJ890AS (/dev/sr0)"
    QString name() const;
};

// What the drive says the disc holds: every track's INDEX 01 and the
// lead-out, as LBAs (sector 0 is where track 1 starts on a pressed CD).
struct DriveToc {
    struct Track {
        int number = 0;
        bool audio = false;
        qint64 lba = 0;
    };
    QList<Track> tracks;
    qint64 leadout = 0;
    bool multiSession = false;
    bool hasAudio() const;
};

// Where a file system keeps things: a file, a folder's records, or its own
// tables, as sectors of 2048 bytes from the start of the track.
struct IsoExtent {
    QString path;        // "/ANIMS/MAGIC7.VID", "/ANIMS/" (a folder), "(volume descriptors)"
    qint64 lba = 0;
    qint64 sectors = 0;
};
// Every extent of an ISO 9660 file system (its primary names). `sector`
// reads one 2048-byte sector into the buffer, false if it cannot. The input
// is untrusted: the walk is bounded and visits a folder once.
std::optional<QList<IsoExtent>> isoExtents(const std::function<bool(qint64, QByteArray *)> &sector, QString *why);
// The disc carries SafeDisc: its marker file is in the root.
bool hasSafeDisc(const QList<IsoExtent> &extents);
// Of the sectors in `lbas`, how many are in an extent, and the extents' paths.
struct ErrorPlaces {
    int inExtents = 0;
    QStringList paths;
};
ErrorPlaces errorPlaces(const QList<IsoExtent> &extents, QList<qint64> lbas);

// The drives, and reading them; tests put a fake one in.
class DriveAccess {
public:
    virtual ~DriveAccess();
    // /sys/class/block/sr*, in number order.
    virtual QList<OpticalDrive> drives();
    // nullopt with *why, a sentence ("there is no disc in /dev/sr0").
    virtual std::optional<DriveToc> toc(const QString &device, QString *why);
    // The first track's file system, 2048 bytes a sector, as many sectors as
    // its volume descriptor says.
    virtual bool readIso(const QString &device, const QString &dest,
                         const std::function<void(qint64, qint64)> &progress, QString *why);
    // The first track's file system, read through the drive's block device.
    virtual std::optional<QList<IsoExtent>> files(const QString &device, QString *why);
    // How often the drive tries a sector again before it says it cannot be
    // read (MODE SENSE, error recovery page), and setting that until the
    // drive is reset (MODE SELECT, not saved).
    virtual std::optional<int> readRetries(const QString &device, QString *why);
    virtual bool setReadRetries(const QString &device, int count, QString *why);
};
DriveAccess &systemDrives();

// The drive a path names (/dev/cdrom is followed to /dev/sr0); nullopt if it
// is none of `drives`.
std::optional<OpticalDrive> driveFor(const QString &path, const QList<OpticalDrive> &drives);

// $XDG_CONFIG_HOME/whipper/whipper.conf, else ~/.config/whipper/whipper.conf.
QString whipperConfPath();
// The read_offset of the drive's [drive:...] section; nullopt if there is
// none, which means whipper has not been set up for that drive.
std::optional<int> whipperReadOffset(const OpticalDrive &d, const QString &confPath);

// One track of a .toc file cdrdao read-cd --read-raw wrote. All sectors are
// 2352 bytes, in one data file.
struct CdrdaoTrack {
    int number = 0;
    bool audio = false;
    QString mode;            // AUDIO, MODE1_RAW, MODE2_RAW
    qint64 zeroPregap = 0;   // sectors before the file's, not in the file
    qint64 filePregap = 0;   // sectors in the file before INDEX 01 (INDEX 00)
    qint64 fileOffset = 0;   // byte where the track's first sector in the file is
    qint64 fileSectors = 0;  // its sectors in the file, filePregap included
    qint64 zeroPostgap = 0;  // sectors after the file's, not in the file
    QList<qint64> indexes;   // INDEX 02 onwards, sectors after INDEX 01
    qint64 lba = 0;          // INDEX 01 on the disc
};
struct CdrdaoToc {
    QString dataFile;        // as the .toc names it
    QList<CdrdaoTrack> tracks;
    qint64 leadout = 0;
};
std::optional<CdrdaoToc> parseCdrdaoToc(const QByteArray &text, QString *why);

// cdrdao keeps raw audio big-endian; a .cue's BINARY means little-endian.
// Swaps every audio sector in the file, in place.
bool swapAudioBytes(const QString &bin, const CdrdaoToc &toc, QString *why);

// A .cue for the toc's tracks in `binName` (one FILE ... BINARY).
QByteArray ripCueText(const CdrdaoToc &toc, const QString &binName);

// "" if the image's tracks start where the drive says they do, else what
// differs.
QString tocMismatch(const DriveToc &drive, const DiscToc &image);

// Whipper's track files (track01.flac... in `dir`, decoded with `flac`)
// written over the audio sectors of the .bin. A track is taken only if it is
// exactly as long as the drive's table says; *notes says which were and why
// others were not. False with *why only if the .bin could not be written.
bool spliceWhipperAudio(const QString &bin, const CdrdaoToc &toc, const DriveToc &drive,
                        const QString &dir, const QString &flac, QStringList *notes, QString *why);

// A helper's output in lines as it comes: split at \n and at \r (progress
// redrawn in place), made printable, trimmed, empty ones dropped.
class OutputLines {
public:
    QStringList take(const QByteArray &chunk);
    QStringList finish();   // what is left without an end

private:
    QByteArray m_rest;
};

// cdrdao read-cd's lines: what is worth telling of them. Positions
// ("00:12:00") say nothing; read errors are told once, then counted. A disc
// with SafeDisc has its unreadable sectors on purpose.
class CdrdaoWatch {
public:
    explicit CdrdaoWatch(bool safeDisc = false) : m_safeDisc(safeDisc) {}
    // The line to say, or "".
    QString feed(const QString &line);
    // At the end: how many sectors could not be read and whether files are
    // among them (`files` is the disc's file system, if it could be read),
    // or "".
    QString summary(const std::optional<QList<IsoExtent>> &files) const;
    int errors() const { return m_errors; }
    const QList<qint64> &errorSectors() const { return m_sectors; }

private:
    bool m_safeDisc;
    int m_errors = 0;
    QList<qint64> m_sectors;
};

// whipper cd rip's lines (its log on stderr, its progress on stdout): the
// lines worth telling, and how far it is through the disc's audio.
class WhipperWatch {
public:
    explicit WhipperWatch(int audioTracks) : m_audio(audioTracks) {}
    QString feed(const QString &line);
    double fraction() const;   // 0..1

private:
    int m_audio;
    QList<int> m_started;
    double m_part = 0;   // of the track being read: test read, then copy
    int m_checked = 0;   // the track whose CRCs came last
    bool m_arMissing = false;
};

// A file name from a volume label: letters, digits, . _ - kept, spaces made
// _, the rest dropped; "disc" if nothing is left.
QString ripBaseName(const QString &label);

} // namespace tb
