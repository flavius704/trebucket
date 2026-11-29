// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// CD and DVD images: .iso, .cue with its .bin files, .mds with its .mdf, and
// a bare .bin, .mdf or .img. Everything here is untrusted input: a .cue or
// .mds names its data files, and such a name only ever means a file beside
// it, looked for in any case.
namespace tb {

// Where the first data track's sectors are. It is read only if it holds an
// ISO 9660 file system (with Joliet or Rock Ridge names if it has them).
struct DiscLayout {
    QString data;            // the file the sectors are in, absolute
    qint64 start = 0;        // where the track's first sector is
    int sectorSize = 2048;   // 2048, 2336, 2352 or 2448 (with subchannel)
    int userOffset = 0;      // where the 2048 bytes of data are in a sector
    qint64 sectors = 0;      // in the track
};

// One track as a player sees it. Positions follow the .cue rules: INDEX
// times are places in the file, PREGAP and POSTGAP are sectors on the disc
// that the file does not hold.
struct DiscTrack {
    int number = 0;          // 1 to 99
    bool audio = false;
    QString file;            // absolute
    qint64 offset = 0;       // byte where INDEX 01 is in the file
    qint64 sectors = 0;      // from INDEX 01 to the end of the track in the file
    int sectorSize = 2352;   // bytes a sector takes in the file
    int userOffset = 0;      // data tracks: where the 2048 bytes are in a sector
    qint64 lba = 0;          // where INDEX 01 is on the disc
    qint64 pregap = 0;       // sectors before INDEX 01 on the disc: INDEX 00 and PREGAP
};

struct DiscToc {
    QList<DiscTrack> tracks;
    qint64 leadout = 0;      // the first sector after the last track
};

// By the name alone: what Reader hands to discLayout().
bool isDiscImageName(const QString &path);

// Where the data is; nullopt with *why, a sentence.
std::optional<DiscLayout> discLayout(const QString &path, QString *why);

// Every track. Unlike discLayout() it needs every file the image names to be
// raw sectors: a .cue with WAVE or MP3 tracks has data, but no table here.
std::optional<DiscToc> discToc(const QString &path, QString *why);

// "disc-sha256:" and the hash of the data track's file system: the 2048
// bytes of each sector, as many sectors as its volume descriptor says. The
// same disc gives the same hash as an .iso, a .cue with raw sectors or an
// .mds, whatever the ripper kept after the file system. Audio is not in it:
// no two drives read audio to the same bytes.
std::optional<QString> discDataHash(const QString &path, QString *why,
                                    const std::function<void(qint64, qint64)> &progress = {});

// The audible length of each audio track in seconds, to 10 ms: from its
// first to its last sound louder than -66 dBFS, so gaps, pregaps and the
// silence a master pads a track with are left out, and so is a click of
// under 0.2 s at either end with 0.5 s of silence before the music. Empty for a disc with no audio;
// nullopt with *why if the tracks cannot be read (a .cue with WAVE files).
std::optional<QList<double>> discAudioLengths(const QString &path, QString *why,
                                              const std::function<void(qint64, qint64)> &progress = {});

// The names of the files a .cue or .mds keeps its tracks in, as it writes
// them (the last part only), each once; empty for any other image. Unlike
// discToc() it does not look for them: they may be in an archive yet.
std::optional<QStringList> discFileNames(const QString &path, QString *why);

// The name and serial number Windows gives a disc: from the Joliet volume
// descriptor if there is one, else from the primary one.
struct DiscVolume {
    QString label;
    quint32 serial = 0;
};
std::optional<DiscVolume> discVolume(const QString &path, QString *why);

// The words of a .cue line, a quoted one as one word without its quotes,
// and a .cue time ("mm:ss:ff") in sectors, -1 if it is none.
QList<QByteArray> cueWords(const QByteArray &line);
qint64 cueTime(const QByteArray &t);

} // namespace tb

