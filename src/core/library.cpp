// SPDX-License-Identifier: EUPL-1.2
#include "library.h"
#include "lock.h"
#include "remote.h"
#include "settings.h"
#include "util.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>

namespace tb {

QString canonicalFolder(const QString &path)
{
    const QString abs = QDir::cleanPath(QFileInfo(expandTilde(path)).absoluteFilePath());
    const QString canon = QFileInfo(abs).canonicalFilePath();
    return canon.isEmpty() ? abs : canon;
}

QString Library::path() { return configDir() + QStringLiteral("/library.json"); }

// Relative entries are relative to the config dir as set, also while the
// library is read from the local copy.
static QString baseFor(const QString &file)
{
    if (QDir::cleanPath(file) == QDir::cleanPath(Library::path()))
        return configDirTarget();
    return QFileInfo(file).absolutePath();
}

// Entries may be relative to the library file's folder (library/relativePaths,
// or hand-written); in memory they are always absolute.
static QStringList parse(const QJsonObject &o, const QString &base)
{
    QStringList out;
    for (const QJsonValue &v : o.value(QLatin1String("games")).toArray()) {
        QString p = v.isObject() ? v.toObject().value(QLatin1String("path")).toString() : v.toString();
        if (p.isEmpty())
            continue;
        p = resolvePath(base, p);
        if (!out.contains(p))
            out << p;
    }
    return out;
}

bool Library::write(const QString &file, const QStringList &folders, bool relative, QString *err)
{
    const QDir base(baseFor(file));
    QJsonArray arr;
    for (const QString &p : folders)
        arr.append(relative && QDir::isAbsolutePath(p) ? base.relativeFilePath(p) : p);
    return atomicWrite(file, toJson(QJsonObject{{QStringLiteral("version"), 1}, {QStringLiteral("games"), arr}}), err);
}

bool Library::load(QString *err)
{
    const bool ok = loadShared(err);
    for (const QString &f : remoteLibraryFolders())
        if (!folders.contains(f))
            folders << f;
    return ok;
}

bool Library::loadShared(QString *err)
{
    folders.clear();
    if (!QFileInfo::exists(path()))
        return true;
    const auto obj = readJsonObject(path(), err);
    if (!obj)
        return false;
    folders = parse(*obj, baseFor(path()));
    return true;
}

bool Library::modify(const std::function<bool(QStringList &)> &fn, QString *err)
{
    auto lock = lockForWrite(path(), err);
    if (!lock)
        return false;
    Library lib;
    if (!lib.loadShared(err))
        return false;
    QStringList f = lib.folders;
    if (!fn(f))
        return false;
    return write(path(), f, relativeLibraryPaths(), err);
}

QList<Game> Library::loadGames() const
{
    // Folders that may be offline are checked all at once, not one stuck
    // network mount after the other.
    if (localCopyEnabled()) {
        QList<QPair<QString, QStringList>> probe;
        for (const QString &f : folders)
            probe.append({QDir::cleanPath(f), {QLatin1String(kGameFile)}});
        probeDirs(probe);
    }
    QList<Game> out;
    for (const QString &f : folders)
        out.append(Game::load(f));
    return out;
}

QStringList Library::ids(const QString &exceptFolder) const
{
    QStringList out;
    for (const QString &f : folders) {
        if (!exceptFolder.isEmpty() && canonicalFolder(f) == canonicalFolder(exceptFolder))
            continue;
        const Game g = Game::load(f);
        if (!g.missing)
            out << g.id();
    }
    return out;
}

QString Library::uniqueId(const QString &base, const QString &exceptFolder) const
{
    const QStringList taken = ids(exceptFolder);
    QString id = base;
    for (int i = 2; taken.contains(id); ++i)
        id = base + QLatin1Char('-') + QString::number(i);
    return id;
}

std::optional<Game> Library::resolve(const QString &ref, QString *err, ResolveError *code, bool allowOutside) const
{
    if (code)
        *code = ResolveError::None;
    const bool looksLikePath = ref.contains(QLatin1Char('/')) || ref == QLatin1String(".") || ref.startsWith(QLatin1Char('~'));
    if (looksLikePath || QFileInfo(ref).isDir()) {
        const QString want = canonicalFolder(ref);
        for (const QString &f : folders)
            if (canonicalFolder(f) == want)
                return Game::load(f);
        if (allowOutside && QFileInfo::exists(want + QLatin1Char('/') + QLatin1String(kGameFile)))
            return Game::load(want);
        if (looksLikePath) {
            if (err)
                *err = QStringLiteral("%1 is not in the library").arg(ref);
            if (code)
                *code = ResolveError::NotFound;
            return std::nullopt;
        }
    }
    QList<Game> matches;
    for (const QString &f : folders) {
        Game g = Game::load(f);
        if (!g.missing && g.id() == ref)
            matches.append(g);
    }
    if (matches.size() == 1)
        return matches.first();
    if (matches.isEmpty()) {
        if (err)
            *err = QStringLiteral("no game with id '%1' in the library").arg(ref);
        if (code)
            *code = ResolveError::NotFound;
    } else {
        if (err)
            *err = QStringLiteral("id '%1' is used by %2 games; use the folder path").arg(ref).arg(matches.size());
        if (code)
            *code = ResolveError::Ambiguous;
    }
    return std::nullopt;
}

} // namespace tb
