// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

namespace tb {

// The library: a list of game folder paths in configDir()/library.json. No
// scanning, no root dir. Paths are absolute, or relative to the library
// file's folder when library/relativePaths is on.
class Library {
public:
    static QString path();

    QStringList folders;

    // library.json, then the remote games of this machine (remote.h).
    bool load(QString *err = nullptr);
    // library.json only: what is written back.
    bool loadShared(QString *err = nullptr);
    // Read-modify-write under the library lock; `fn` returns false to abort.
    static bool modify(const std::function<bool(QStringList &)> &fn, QString *err = nullptr);
    // Writes absolute `folders` to `file`, relative to its folder if asked.
    static bool write(const QString &file, const QStringList &folders, bool relative, QString *err = nullptr);

    QList<Game> loadGames() const;

    enum class ResolveError { None, NotFound, Ambiguous };
    // `ref` is a game id or a game folder path (inside the library or not,
    // if allowOutside).
    std::optional<Game> resolve(const QString &ref, QString *err, ResolveError *code = nullptr,
                                bool allowOutside = false) const;
    // Ids of all library games except the one in `exceptFolder`.
    QStringList ids(const QString &exceptFolder = QString()) const;
    QString uniqueId(const QString &base, const QString &exceptFolder = QString()) const;
};

QString canonicalFolder(const QString &path);

} // namespace tb
