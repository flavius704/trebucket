// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

enum class EntryType : char { File = 'f', Dir = 'd', Link = 'l' };

struct Entry {
    EntryType type = EntryType::File;
    quint32 mode = 0;      // permission bits
    qint64 size = 0;
    qint64 mtimeNs = 0;
    QByteArray hash;       // File: XXH3-128 hex of the content. Link: target.
    bool sameContent(const Entry &o) const { return type == o.type && hash == o.hash; }
};

// State of a work dir. `current` is the tree as of the last save (extract +
// overlay, updated by each checkpoint); `original` is the archive's own
// content, used to drop data copies that match the original again.
struct Manifest {
    QMap<QString, Entry> current;
    QMap<QString, Entry> original;

    bool save(const QString &path, QString *err = nullptr) const;
    static std::optional<Manifest> load(const QString &path, QString *err = nullptr);
};

struct Change {
    enum Kind { Changed, New, Deleted };
    Kind kind;
    QString path;
    EntryType type;
};

// Paths that are never saved: exclude globs and `external` paths.
struct IgnoreRules {
    QStringList exclude;
    QStringList external;
    bool ignored(const QString &rel) const;
};

struct DiffResult {
    QList<Change> changes;           // deletions first, then by path
    QMap<QString, Entry> scanned;    // new state of changed/new/touched paths
    QStringList touched;             // mtime changed, content identical
    QStringList errors;
    int count(Change::Kind k) const;
};

// Compares the tree under `root` with `m.current`. Never follows symlinks.
// A file counts as changed only if size or mtime differ and the hash
// confirms it. What cannot be read is in `errors`, never a deletion.
DiffResult diffTree(const QString &root, const Manifest &m, const IgnoreRules &ignore);

// Updates `m.current` to the scanned state (after the changes were saved).
void applyDiffToManifest(Manifest &m, const DiffResult &d);

// Scans one path (lstat); hashes regular files when `hash` is set.
std::optional<Entry> scanPath(const QString &full, bool hash, QString *err = nullptr);

} // namespace tb
