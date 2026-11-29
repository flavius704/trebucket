// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

// RTPatch (Pocket Soft) binary patches, as shipped by many 1990s and 2000s
// game updates: a .rtp file, or a self-applying .exe with the patch appended
// after the PE image. One patch changes several files and may know several
// versions of each; every source and target is identified by its size and a
// 30-bit checksum. Only MODIFY records with one source each are applied;
// a patch with anything else is refused as a whole.
//
// The format is undocumented. The container layout, the diff codec and the
// opcode semantics follow rtptool by Sandy Carter (bwrsandman), MIT licence,
// https://github.com/bwrsandman/rtptool. The registry block of 5.x patches
// is our own finding.

bool isRtpPath(const QString &path);  // ends in .rtp or .exe (any case)

struct RtpEntry {
    QString name;     // the 8.3 name
    QString altName;  // the long name, when the patch has one
    qint64 size = 0;
    quint32 sum = 0;  // rtpChecksum of the whole file
};

struct RtpRecord {
    enum Type { Rename = 2, New = 3, Modify = 4, Mkdir = 5, Delete = 6 };
    int type = 0;
    QString name;            // as in the patch, e.g. "DATA\events.lod"
    qint64 sourceCount = 0;  // as stored; MODIFY only
    QList<RtpEntry> sources;
    QList<RtpEntry> targets;
    qint64 dataOffset = 0;   // the compressed diff, in the file given to rtpParse
    qint64 dataSize = 0;
};

struct RtpPatch {
    int version = 0;
    quint16 flags = 0;
    qint64 offset = 0;  // where the patch starts (after the PE image of an .exe)
    QStringList dirs;
    QList<RtpRecord> records;
};

QString rtpTypeName(int type);

// Parses a .rtp file, or the patch at the end of a self-applying .exe.
std::optional<RtpPatch> rtpParse(const QByteArray &file, QString *err);
std::optional<RtpPatch> rtpParseFile(const QString &path, QString *err);

// Why `patch` cannot be applied by trebucket (a record type or a
// multi-source record it does not support), or empty.
QString rtpUnsupported(const RtpPatch &patch);

// The checksum the patch stores for each source and target.
quint32 rtpChecksum(const QByteArray &data);

// The opcode stream of one diff. Fails past `maxOut` bytes.
std::optional<QByteArray> rtpDecompress(const QByteArray &file, qint64 offset, qint64 size, qint64 maxOut, QString *err);

// Runs an opcode stream over `source`, giving exactly `targetSize` bytes.
// Strict: a copy past the source, a write past the target or a stream
// without its end fails.
std::optional<QByteArray> rtpRun(const QByteArray &source, const QByteArray &ops, qint64 targetSize, qint64 sourceCount, QString *err);

// Applies one MODIFY record to `source`, which must be its sources[0]; the
// result is checked against targets[0].
std::optional<QByteArray> rtpApplyRecord(const QByteArray &file, const RtpRecord &rec, const QByteArray &source, QString *err);

// Applies the patch file `patch` to the files under `dir`, all or nothing.
// A record's path is used when its folder exists in `dir` (any case),
// otherwise its file name in `dir` itself, so variant folders such as
// "1\GAME.EXE" land on the root file. Each file is matched against every
// version the patch knows for it: a known source is patched, a known target
// is left alone, a missing file is skipped; anything else fails. `changed`
// gets the work-dir paths written, `notes` what was skipped and why.
// Files in `skip` (work-dir paths, any case, / or \) are left alone
// whatever they hold, e.g. a version the patch does not know. On failure
// `*mismatch` (if given) tells whether the files were the wrong ones (a
// version the patch does not know, or none of its files there) rather than
// the patch being unreadable, unsupported or broken.
bool rtpApplyFile(const QString &patch, const QString &dir, QStringList *changed, QStringList *notes, QString *err,
                  const QStringList &skip = {}, bool *mismatch = nullptr);

// A `skip` entry as rtpApplyFile compares it: lower case, / separated.
QString rtpSkipKey(const QString &entry);

} // namespace tb
