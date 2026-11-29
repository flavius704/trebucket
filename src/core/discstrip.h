// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

namespace tb {

// A .cue whose first track is data and the rest audio, made small: the
// audio tracks stay as they are, byte for byte and under the same numbers,
// and the data track is rebuilt to hold only the files that match `keep`
// (globs, any case; none: an empty file system), with the folders they are
// in. Files that match `stub` (and not `keep`) stay as empty files under
// the same names and dates, for a program that only looks whether a file
// is there. Whatever no kept file points at goes: other files, SafeDisc's
// unreadable sectors, the padding after the file system.
//
// The rebuilt track is MODE1/2352 with its own error correction, at least
// four seconds long. Its volume descriptors are the old ones with only the
// places and sizes changed, so the label, dates and publisher stay, and the
// serial number Windows reports stays too. The El Torito boot record and
// Rock Ridge go; a Joliet tree stays, and globs match its names if there is
// one, else the ISO 9660 names without ";1".
//
// `cueOut` and `binOut` are written; `binName` is what `cueOut` calls the
// .bin. Nothing else is touched.
struct StripResult {
    QStringList kept;              // files kept, as matched
    QStringList stubbed;           // files kept as empty files
    QStringList unmatched;         // patterns that matched nothing, keep then stub
    QStringList notes;             // what was left out besides files, sentences
    qint64 before = 0;             // bytes: the .cue and the files it names
    qint64 after = 0;              // the new .cue and .bin
    qint64 dataSectors = 0;        // of the rebuilt data track
    int audioTracks = 0;
};

std::optional<StripResult> stripDataTrack(const QString &cue, const QString &cueOut, const QString &binOut,
                                          const QString &binName, const QStringList &keep, const QStringList &stub,
                                          const std::function<void(qint64 done, qint64 total)> &progress,
                                          QString *why);

} // namespace tb
