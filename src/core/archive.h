// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "manifest.h"

#include <QHash>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

namespace tb {

// Archive formats that archive mode reads (by file name): ZIP and 7z.
// libarchive detects the format from the content; the name is only used to
// tell an archive source from a folder and to pick dialog filters.
bool isArchiveFileName(const QString &path);
QStringList archiveNameFilters();  // {"*.zip", "*.7z"}

struct ArchiveLimits {
    qint64 maxSize = 64LL << 30;     // total uncompressed bytes
    qint64 maxFiles = 1000000;
    double warnRatio = 200.0;        // uncompressed / archive size
};

// Where a layer's entries land in the work dir: `strip` leading components
// are dropped, the rest is filtered by include/exclude globs and put under
// `into`.
struct LayerMap {
    int strip = 0;
    QString into;                    // a safe relative path (safeEntryPath)
    QStringList include, exclude;
    // The work-dir path of a (safe) entry path; nullopt if it is left out.
    std::optional<QString> apply(const QString &rel) const;
};

// Case-insensitive lookup of the paths already in a work dir.
class CaseIndex {
public:
    void add(const QString &rel);
    // `rel` with every leading part that already exists (in any case)
    // spelled as it exists; the rest as written.
    QString fold(const QString &rel) const;
    bool isEmpty() const { return m_lower.isEmpty(); }
private:
    QHash<QString, QString> m_lower;
};

struct ExtractOptions {
    QString encoding = QStringLiteral("CP437");  // ZIP names without the UTF-8 flag (7z names are always Unicode)
    ArchiveLimits limits;
    QStringList skip;                // `external` paths: not extracted
    LayerMap map;
    // A layer over earlier ones: `dest` already holds them (and `m` their
    // entries); files replace files, and paths match existing ones
    // regardless of case.
    bool overlay = false;
    // Only these work-dir paths (as folded in overlay mode), or everything
    // if null: a kept build gets single files back from their layer.
    const QSet<QString> *only = nullptr;
    // copyFolder: move the files instead of copying them (from a folder made
    // for this, such as an extractor's output); copies across filesystems.
    bool move = false;
    std::function<void(qint64 done, qint64 total)> progress;
    // Called for each file or link written, with its path in the work dir
    // and, for copyFolder, its path in the folder (empty for archives).
    std::function<void(const QString &from, const QString &rel)> placed;
};

struct ExtractResult {
    bool ok = false;
    QString error;
    QStringList warnings;
    qint64 files = 0;
    qint64 bytes = 0;
};

// Normalises an archive entry name: '\' counts as a separator, "." and empty
// components are dropped. Rejects absolute paths, ".." and drive letters.
// Returns an empty string for the root entry.
std::optional<QString> safeEntryPath(const QString &name, QString *why);

// Extracts into `dest` (which must exist and be empty), filling m->current and
// m->original. Archives are untrusted: unsafe names abort the extraction;
// device files, FIFOs, sockets and links that leave `dest` are skipped;
// setuid/setgid/sticky bits are dropped; size/count limits and free space
// are checked first.
ExtractResult extractArchive(const QString &archive, const QString &dest, const ExtractOptions &opts, Manifest *m);

// Copies a folder layer into `dest` (regular files and directories; links
// and special files are skipped), with the same mapping, limits and overlay
// rules as extractArchive. Files keep their mode (plus owner rw) and mtime.
ExtractResult copyFolder(const QString &src, const QString &dest, const ExtractOptions &opts, Manifest *m);

// Extracts one regular file (matched regardless of case) to `destFile`,
// atomically. Returns false with `*err` empty if the archive has no such file.
bool extractEntry(const QString &archive, const QString &encoding, const QString &rel, const QString &destFile,
                  QString *err);

struct ArchiveEntryInfo {
    QString path;
    EntryType type = EntryType::File;
    qint64 size = 0;
    quint32 mode = 0;
};
bool listArchive(const QString &archive, const QString &encoding, QList<ArchiveEntryInfo> *out, QString *err);

// Reads every entry's data (ZIP CRCs are checked by libarchive). With
// `contentHash`, also computes the layer's content hash (see below) with
// `map` (strip/include/exclude; `into` is ignored).
ExtractResult testArchive(const QString &archive, const QString &encoding, const LayerMap *map = nullptr,
                          QString *contentHash = nullptr);

// Content hash of a layer: what it contributes, independent of how it is
// packed. The regular files left after strip/include/exclude, sorted by
// UTF-8 path, each as "path\0<sha256 hex of the file>\n", hashed with
// SHA-256. A repack (other compression, order, timestamps, solid or not,
// archive or folder) keeps it; changing a file or a name changes it.
std::optional<QString> folderContentHash(const QString &folder, const LayerMap &map, QString *err);

// The files and folders an image's file system holds, as unpack() writes
// them: for a disc, Rock Ridge names if it has them, else Joliet, else ISO
// 9660, with version numbers (";1") and a trailing "." dropped. Keyed by the
// upper-cased path, since DOS and Windows discs are read regardless of case;
// a folder implied by a file counts as one. Dates, attributes, the volume
// label, where files lie and any sector outside them are not in it.
struct FsEntry {
    QString path;            // as the image spells it
    bool dir = false;
    qint64 size = 0;
    QByteArray sha256;       // hex; empty for a folder
};
using FsManifest = QMap<QString, FsEntry>;
std::optional<FsManifest> imageFsManifest(const QString &image, QString *err,
                                          const std::function<void(qint64 done, qint64 total)> &progress = {});

// SHA-256 (hex) of a manifest: per entry, sorted by the UTF-8 upper-cased
// path, "D\0PATH\n" for a folder or "F\0PATH\0SIZE\0SHA256\n" for a file.
QString fsManifestHash(const FsManifest &m);

// Two manifests side by side: what is only in one, and what differs.
struct FsDiff {
    QStringList onlyA, onlyB, differ;   // paths as A spells them (B for onlyB)
};
FsDiff compareFsManifests(const FsManifest &a, const FsManifest &b);

// XXH3 hashes of the given entries (all regular files if `wanted` is empty).
std::optional<QMap<QString, QByteArray>> hashArchiveEntries(const QString &archive, const QString &encoding,
                                                           const QSet<QString> &wanted, QString *err);

class Game;
struct Version;
struct Layer;

// One layer as the extractor sees it.
struct LayerSource {
    QString path;       // absolute
    bool archive = true;
    QString encoding;
    LayerMap map;
    QStringList extractor;  // layerExtractor(): unpacked by this program, not read here
};
QList<LayerSource> layerSources(const Game &g, const Version &v);
// The outside program that unpacks an archive layer: its own `extractor`,
// else the one set for its file extension (extractorFor()); empty: read
// with libarchive. Its files are known only once it has run, so only a
// build reads them; verify checks the file's sha256.
QStringList layerExtractor(const Layer &l);
// The command with {in}, {out} and {gamedir} filled in.
QStringList extractorArgv(const QStringList &command, const QString &in, const QString &out, const QString &gameDir);
// Equal for layers that read the same files the same way. The file alone is
// the part before the first \x02.
QString layerKey(const LayerSource &s);

// What the work dir holds after the layers are applied, keyed by work-dir
// path (directories included): which layer each path comes from and under
// what name. Mirrors the extractor's case folding.
struct CompositeEntry {
    int layer = 0;
    QString from;           // path inside that layer
    ArchiveEntryInfo info;  // info.path = the work-dir path
};
bool compositeEntries(const QList<LayerSource> &layers, QMap<QString, CompositeEntry> *out, QString *err);

// True if resolving `rel` under `root` (following symlinks hop by hop) stays
// inside `root`.
bool resolvesInside(const QString &root, const QString &rel);

} // namespace tb
