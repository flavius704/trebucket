// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QSet>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

// Text patches, applied in-process (.bps patches: see bps.h). Accepted:
//  - unified diffs (diff -u, git diff): every context line must match. A hunk
//    may be found at an offset, as with `git apply`, but there is no fuzz; a
//    hunk starting at line 1 must match at the top, one without trailing
//    context at the end;
//  - git's extended headers: new/deleted files, modes (the executable bit),
//    renames and copies;
//  - git binary patches (git diff --binary): `literal` and `delta` hunks,
//    base85 + zlib. When the index line has hashes, the file is checked
//    against them before and after.
// A patch applies all or nothing: every file is worked out in memory first
// and nothing is written if any part fails. Paths are matched regardless
// of case, so a patch made against Game.ini applies to GAME.INI.

// The files a patch touches, as paths after stripping `strip` components.
struct PatchFiles {
    QStringList files;      // every path the patch reads or writes
    QSet<QString> created;  // made by the patch (need not exist)
    QSet<QString> deleted;  // removed by the patch (renames included)
};
std::optional<PatchFiles> patchFiles(const QString &patch, int strip, QString *err);

// Applies the patch file `patch` to the folder `dir`. `changed` gets the
// work-dir paths written or removed, as spelled on disk. On failure
// `*mismatch` (if given) tells whether the files were not the ones the
// patch was made against (a hunk or hash that does not match, a file
// missing or already there) rather than the patch being unreadable or a
// file being unreadable, unwritable or outside `dir`.
bool applyPatch(const QString &patch, int strip, const QString &dir, QStringList *changed, QString *err,
                bool *mismatch = nullptr);

// A git-style patch (diff --git a/… b/…; strip 1) that turns `orig` into
// `mod`: two files, or two folders compared file by file. Text files get
// unified hunks with 3 lines of context, binary files (a NUL byte in the
// first 8000 bytes, as git decides) a GIT binary patch. For two files,
// `path` is the work-dir path written into the patch. `files` gets the
// number of files that differ; an empty result with no error means none.
std::optional<QByteArray> makePatch(const QString &orig, const QString &mod, const QString &path, int *files,
                                    QString *err);

// Checks that `patch` (strip 1) turns `orig` into `mod` without touching
// the disk: the result of every file must match.
bool checkPatch(const QByteArray &patch, const QString &orig, const QString &mod, const QString &path, QString *err);

} // namespace tb
