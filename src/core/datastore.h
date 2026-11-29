// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "manifest.h"

#include <QList>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>

namespace tb {

class Game;
struct Version;

// The data dirs of one archive-mode version and the rules that route each
// path to one of them. Layout of a data dir:
//   files/        changed and new files, mirrored by path
//   deleted.txt   paths deleted relative to the archive, one per line
//   wine/         Wine saveDirs (linked from the prefix, not diffed)
class DataStore {
public:
    struct Dir {
        QString path;     // absolute
        bool shared = false;  // another version uses it too
    };
    struct Rule {
        QStringList globs;
        int dir;
    };

    DataStore() = default;
    DataStore(const QString &defaultDir, const QList<QPair<QStringList, QString>> &rules,
              const QSet<QString> &sharedDirs = {});
    // Of the profile in use (profiles.h), or of `profile`.
    static DataStore forVersion(const Game &g, const Version &v);
    static DataStore forVersion(const Game &g, const Version &v, const QString &profile);

    const QList<Dir> &dirs() const { return m_dirs; }
    int route(const QString &rel) const;
    const Dir &dirFor(const QString &rel) const { return m_dirs.at(route(rel)); }

    // Copies files/ of each dir over the extracted tree and applies
    // deleted.txt; only paths the dir's rule covers. Updates m.current.
    // With skipSame, a file whose m.current entry and copy in the tree have
    // the stored file's size and mtime is left alone (a kept build).
    bool apply(const QString &root, Manifest &m, QStringList *warnings, QString *err, bool skipSame = false) const;
    // Changes whenever anything under files/ or deleted.txt of any dir
    // changes (paths, sizes, mtimes): a kept build re-applies the store
    // only then.
    QString stamp() const;

    struct Report {
        int changed = 0, added = 0, deleted = 0, reverted = 0;
        QStringList errors;
        bool ok() const { return errors.isEmpty(); }
        QString summary() const;
    };
    // Saves a diff into the data dirs and updates m.current.
    Report save(const QString &root, const DiffResult &diff, Manifest &m) const;

    struct Item {
        QString path;
        QString dir;         // absolute data dir
        bool deleted = false;
        EntryType type = EntryType::File;
        qint64 size = 0;
    };
    QList<Item> list() const;

    static QString filesDir(const QString &dir) { return dir + QStringLiteral("/files"); }
    static QString deletedFile(const QString &dir) { return dir + QStringLiteral("/deleted.txt"); }
    static QStringList readDeleted(const QString &dir);
    static bool writeDeleted(const QString &dir, const QStringList &paths, QString *err);

private:
    QList<Dir> m_dirs;
    QList<Rule> m_rules;
};

// Copies a regular file (atomically: temp + rename in the target dir),
// keeping mode and mtime. Returns the entry of the copy, hash included.
std::optional<Entry> copyFileAtomic(const QString &src, const QString &dst, QString *err);

} // namespace tb
