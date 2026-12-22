// SPDX-License-Identifier: EUPL-1.2
#include "datastore.h"
#include "profiles.h"
#include "game.h"
#include "glob.h"
#include "hash.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

DataStore::DataStore(const QString &defaultDir, const QList<QPair<QStringList, QString>> &rules,
                     const QSet<QString> &sharedDirs)
{
    auto indexOf = [&](const QString &d) {
        const QString c = QDir::cleanPath(d);
        for (int i = 0; i < m_dirs.size(); ++i)
            if (m_dirs[i].path == c)
                return i;
        m_dirs.append({c, sharedDirs.contains(c)});
        return int(m_dirs.size() - 1);
    };
    indexOf(defaultDir);
    for (const auto &r : rules)
        m_rules.append({r.first, indexOf(r.second)});
}

DataStore DataStore::forVersion(const Game &g, const Version &v) { return forVersion(g, v, currentProfile()); }

DataStore DataStore::forVersion(const Game &g, const Version &v, const QString &profile)
{
    QList<QPair<QStringList, QString>> rules;
    for (const DataRule &r : v.dataRules)
        rules.append({r.paths, g.resolveDir(withProfile(r.dir, profile))});
    QSet<QString> shared;
    for (const QString &d : g.dataDirs(v, profile))
        if (!g.versionsUsingDataDir(d, v.id, profile).isEmpty())
            shared.insert(d);
    return DataStore(g.dataDir(v, profile), rules, shared);
}

int DataStore::route(const QString &rel) const
{
    for (const Rule &r : m_rules)
        if (globMatchAny(r.globs, rel))
            return r.dir;
    return 0;
}

QString DataStore::Report::summary() const
{
    QString s = QStringLiteral("%1 changed, %2 new, %3 deleted").arg(changed).arg(added).arg(deleted);
    if (reverted)
        s += QStringLiteral(", %1 reverted to original").arg(reverted);
    return s;
}

// ---- helpers --------------------------------------------------------------

static bool removeAny(const QString &path, const QString &under, QString *err)
{
    struct stat st;
    if (lstat(enc(path).constData(), &st) != 0)
        return errno == ENOENT || errno == ENOTDIR;
    if (S_ISDIR(st.st_mode))
        return removeTree(path, under, err);
    if (::unlink(enc(path).constData()) != 0 && errno != ENOENT) {
        if (err)
            *err = QStringLiteral("cannot remove %1: %2").arg(path, dec(strerror(errno)));
        return false;
    }
    return true;
}

static void walk(const QString &root, const QString &rel,
                 const std::function<void(const QString &, const struct stat &)> &fn)
{
    const QString dirPath = rel.isEmpty() ? root : root + QLatin1Char('/') + rel;
    DIR *d = opendir(enc(dirPath).constData());
    if (!d)
        return;
    QStringList names;
    while (struct dirent *de = readdir(d))
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
            names << dec(de->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (const QString &n : names) {
        const QString p = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
        struct stat st;
        if (lstat(enc(root + QLatin1Char('/') + p).constData(), &st) != 0)
            continue;
        fn(p, st);
        if (S_ISDIR(st.st_mode))
            walk(root, p, fn);
    }
}

std::optional<Entry> copyFileAtomic(const QString &src, const QString &dst, QString *err)
{
    const int in = ::open(enc(src).constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(src, dec(strerror(errno)));
        return std::nullopt;
    }
    struct stat st {};
    if (fstat(in, &st) != 0) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(src, dec(strerror(errno)));
        ::close(in);
        return std::nullopt;
    }
    const QFileInfo dfi(dst);
    QDir().mkpath(dfi.absolutePath());
    QByteArray tmpl = enc(dfi.absolutePath() + QStringLiteral("/.tb-") + dfi.fileName().left(40) + QStringLiteral(".XXXXXX"));
    const int out = mkostemp(tmpl.data(), O_CLOEXEC);
    if (out < 0) {
        if (err)
            *err = QStringLiteral("cannot write %1: %2").arg(dst, dec(strerror(errno)));
        ::close(in);
        return std::nullopt;
    }
    Hasher h;
    static thread_local QByteArray buf(1 << 20, Qt::Uninitialized);
    qint64 total = 0;
    bool ok = true;
    for (;;) {
        ssize_t n = ::read(in, buf.data(), size_t(buf.size()));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0)
            break;
        h.add(buf.constData(), size_t(n));
        const char *p = buf.constData();
        ssize_t left = n;
        while (left > 0) {
            ssize_t w = ::write(out, p, size_t(left));
            if (w < 0 && errno == EINTR)
                continue;
            if (w < 0) {
                ok = false;
                break;
            }
            p += w;
            left -= w;
        }
        if (!ok)
            break;
        total += n;
    }
    const int e = errno;
    ::close(in);
    if (!ok) {
        ::close(out);
        ::unlink(tmpl.constData());
        if (err)
            *err = QStringLiteral("cannot copy %1: %2").arg(src, dec(strerror(e)));
        return std::nullopt;
    }
    fchmod(out, st.st_mode & 0777);
    struct timespec times[2] = {st.st_atim, st.st_mtim};
    futimens(out, times);
    if (!syncAndClose(out)) {
        const int se = errno;
        ::unlink(tmpl.constData());
        if (err)
            *err = QStringLiteral("cannot write %1: %2").arg(dst, dec(strerror(se)));
        return std::nullopt;
    }
    struct stat dst_st;
    if (lstat(enc(dst).constData(), &dst_st) == 0 && S_ISDIR(dst_st.st_mode))
        removeTree(dst, dfi.absolutePath(), nullptr);
    if (::rename(tmpl.constData(), enc(dst).constData()) != 0) {
        const int re = errno;
        ::unlink(tmpl.constData());
        if (err)
            *err = QStringLiteral("cannot replace %1: %2").arg(dst, dec(strerror(re)));
        return std::nullopt;
    }
    Entry en;
    en.type = EntryType::File;
    en.mode = st.st_mode & 0777;
    en.size = total;
    en.mtimeNs = qint64(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    en.hash = h.hex();
    return en;
}

static bool replaceWithSymlink(const QString &target, const QString &linkPath, const QString &under, QString *err)
{
    if (!removeAny(linkPath, under, err))
        return false;
    QDir().mkpath(QFileInfo(linkPath).absolutePath());
    if (::symlink(enc(target).constData(), enc(linkPath).constData()) != 0) {
        if (err)
            *err = QStringLiteral("cannot create symlink %1: %2").arg(linkPath, dec(strerror(errno)));
        return false;
    }
    return true;
}

static bool ensureDir(const QString &path, const QString &under, QString *err)
{
    struct stat st;
    if (lstat(enc(path).constData(), &st) == 0) {
        if (S_ISDIR(st.st_mode))
            return true;
        if (!removeAny(path, under, err))
            return false;
    }
    return mkpath(path, err);
}

QStringList DataStore::readDeleted(const QString &dir)
{
    QStringList out;
    QFile f(deletedFile(dir));
    if (!f.open(QIODevice::ReadOnly))
        return out;
    for (const QByteArray &l : f.readAll().split('\n')) {
        const QString p = QString::fromUtf8(l).trimmed();
        if (p.isEmpty() || p.startsWith(QLatin1Char('#')))
            continue;
        // "./#name" is the file "#name" (see writeDeleted).
        const QString clean = QDir::cleanPath(p);
        if (clean != QLatin1String("."))
            out << clean;
    }
    return out;
}

bool DataStore::writeDeleted(const QString &dir, const QStringList &pathsIn, QString *err)
{
    QStringList paths = pathsIn;
    paths.removeDuplicates();
    std::sort(paths.begin(), paths.end());
    if (paths.isEmpty()) {
        QFile::remove(deletedFile(dir));
        return true;
    }
    QByteArray out;
    for (const QString &p : paths) {
        // Read back as a comment, or trimmed, without the "./".
        if (p.startsWith(QLatin1Char('#')) || p.at(0).isSpace())
            out += "./";
        out += p.toUtf8() + '\n';
    }
    return atomicWrite(deletedFile(dir), out, err);
}

// ---- apply ----------------------------------------------------------------

bool DataStore::apply(const QString &root, Manifest &m, QStringList *warnings, QString *err, bool skipSame) const
{
    for (int i = 0; i < m_dirs.size(); ++i) {
        const QString files = filesDir(m_dirs[i].path);
        QString firstErr;
        walk(files, QString(), [&](const QString &rel, const struct stat &st) {
            if (!firstErr.isEmpty())
                return;
            if (route(rel) != i) {
                if (warnings && !S_ISDIR(st.st_mode))
                    warnings->append(QStringLiteral("%1/files/%2 is not covered by this dir's rule; skipped")
                                         .arg(m_dirs[i].path, rel));
                return;
            }
            const QString src = files + QLatin1Char('/') + rel;
            const QString dst = root + QLatin1Char('/') + rel;
            QString e;
            if (S_ISDIR(st.st_mode)) {
                if (!ensureDir(dst, root, &e)) {
                    firstErr = e;
                    return;
                }
                if (auto en = scanPath(dst, false))
                    m.current.insert(rel, *en);
            } else if (S_ISLNK(st.st_mode)) {
                auto en = scanPath(src, false);
                if (!en || !replaceWithSymlink(QString::fromUtf8(en->hash), dst, root, &e)) {
                    firstErr = e;
                    return;
                }
                if (auto en2 = scanPath(dst, false))
                    m.current.insert(rel, *en2);
            } else if (S_ISREG(st.st_mode)) {
                if (skipSame) {
                    // Copies keep the mtime: same size and mtime, same file.
                    const auto cur = m.current.constFind(rel);
                    struct stat dst_st;
                    if (cur != m.current.cend() && cur->type == EntryType::File && cur->size == qint64(st.st_size)
                        && cur->mtimeNs == qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec
                        && lstat(enc(dst).constData(), &dst_st) == 0 && S_ISREG(dst_st.st_mode)
                        && dst_st.st_size == st.st_size && dst_st.st_mtim.tv_sec == st.st_mtim.tv_sec
                        && dst_st.st_mtim.tv_nsec == st.st_mtim.tv_nsec)
                        return;
                }
                // Parent dirs that only exist in the data dir.
                QString parent = rel.section(QLatin1Char('/'), 0, -2);
                if (!parent.isEmpty() && !QFileInfo(root + QLatin1Char('/') + parent).isDir()) {
                    if (!ensureDir(root + QLatin1Char('/') + parent, root, &e)) {
                        firstErr = e;
                        return;
                    }
                }
                auto en = copyFileAtomic(src, dst, &e);
                if (!en) {
                    firstErr = e;
                    return;
                }
                m.current.insert(rel, *en);
            }
        });
        if (!firstErr.isEmpty()) {
            if (err)
                *err = firstErr;
            return false;
        }
        for (const QString &rel : readDeleted(m_dirs[i].path)) {
            if (route(rel) != i)
                continue;
            if (rel == QLatin1String("..") || rel.startsWith(QLatin1String("../")) || rel.startsWith(QLatin1Char('/')))
                continue;   // readDeleted() cleaned it: ".." can only lead
            QString e;
            if (!removeAny(root + QLatin1Char('/') + rel, root, &e)) {
                if (err)
                    *err = e;
                return false;
            }
            m.current.remove(rel);
            const QString prefix = rel + QLatin1Char('/');
            for (auto it = m.current.lowerBound(prefix); it != m.current.end() && it.key().startsWith(prefix);)
                it = m.current.erase(it);
        }
    }
    return true;
}

// ---- save -----------------------------------------------------------------

DataStore::Report DataStore::save(const QString &root, const DiffResult &diff, Manifest &m) const
{
    Report r;
    QList<QSet<QString>> deleted;
    QList<QStringList> listed;   // the changes each dir's deleted.txt has to record
    for (const Dir &d : m_dirs) {
        const QStringList was = readDeleted(d.path);
        deleted.append(QSet<QString>(was.begin(), was.end()));
        listed.append(QStringList());
    }
    auto undelete = [&](int i, const QString &p) {
        if (deleted[i].remove(p))
            listed[i] << p;
    };

    QSet<QString> failed;
    QMap<QString, Entry> savedAs;
    for (const Change &c : diff.changes) {
        const int i = route(c.path);
        const Dir &d = m_dirs.at(i);
        const QString target = filesDir(d.path) + QLatin1Char('/') + c.path;
        const QString src = root + QLatin1Char('/') + c.path;
        QString e;
        if (c.kind == Change::Deleted) {
            if (!removeAny(target, filesDir(d.path), &e)) {
                r.errors << e;
                failed.insert(c.path);
                continue;
            }
            if (m.original.contains(c.path) || d.shared) {
                if (!deleted[i].contains(c.path)) {
                    deleted[i].insert(c.path);
                    listed[i] << c.path;
                }
            }
            ++r.deleted;
            continue;
        }
        const Entry now = diff.scanned.value(c.path);
        const auto orig = m.original.constFind(c.path);
        const bool matchesOriginal = orig != m.original.constEnd() && orig->sameContent(now);
        if (matchesOriginal && !d.shared) {
            // Back to the archive's own content: drop the copy. (A directory
            // in files/ may hold other saved files, so it is kept.)
            if (now.type != EntryType::Dir && !removeAny(target, filesDir(d.path), &e)) {
                r.errors << e;
                failed.insert(c.path);
                continue;
            }
            undelete(i, c.path);
            if (c.kind == Change::New)
                ++r.added;
            else
                ++r.changed;
            ++r.reverted;
            continue;
        }
        bool ok = true;
        switch (now.type) {
        case EntryType::Dir:
            ok = ensureDir(target, filesDir(d.path), &e);
            break;
        case EntryType::Link:
            ok = replaceWithSymlink(QString::fromUtf8(now.hash), target, filesDir(d.path), &e);
            break;
        case EntryType::File: {
            const QString parent = QFileInfo(target).absolutePath();
            ok = ensureDir(parent, filesDir(d.path), &e);
            if (ok) {
                auto en = copyFileAtomic(src, target, &e);
                ok = en.has_value();
                // The manifest records what was actually saved; if the file
                // changed while it was scanned, the next diff sees it again.
                if (ok && en->hash != now.hash)
                    savedAs.insert(c.path, *en);
            }
            break;
        }
        }
        if (!ok) {
            r.errors << e;
            failed.insert(c.path);
            continue;
        }
        undelete(i, c.path);
        if (c.kind == Change::New)
            ++r.added;
        else
            ++r.changed;
    }
    for (int i = 0; i < m_dirs.size(); ++i) {
        if (listed[i].isEmpty())
            continue;
        QString e;
        if (!writeDeleted(m_dirs[i].path, deleted[i].values(), &e)) {
            r.errors << e;
            for (const QString &p : std::as_const(listed[i]))
                failed.insert(p);
        }
    }
    // Only successfully saved paths advance the manifest, so failures are
    // retried at the next checkpoint.
    DiffResult applied;
    for (const Change &c : diff.changes)
        if (!failed.contains(c.path))
            applied.changes.append(c);
    for (auto it = diff.scanned.begin(); it != diff.scanned.end(); ++it)
        if (!failed.contains(it.key()))
            applied.scanned.insert(it.key(), savedAs.value(it.key(), it.value()));
    applyDiffToManifest(m, applied);
    return r;
}

QString DataStore::stamp() const
{
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const Dir &d : m_dirs) {
        h.addData(enc(d.path));
        h.addData(QByteArrayView("\0", 1));
        walk(filesDir(d.path), QString(), [&](const QString &rel, const struct stat &st) {
            h.addData(enc(QStringLiteral("%1\t%2\t%3\t%4.%5\n")
                              .arg(rel)
                              .arg(st.st_mode, 0, 8)
                              .arg(qint64(st.st_size))
                              .arg(qint64(st.st_mtim.tv_sec))
                              .arg(qint64(st.st_mtim.tv_nsec))));
        });
        QFile f(deletedFile(d.path));
        if (f.open(QIODevice::ReadOnly))
            h.addData(f.readAll());
        h.addData(QByteArrayView("\n\n", 2));
    }
    return QString::fromLatin1(h.result().toHex());
}

QList<DataStore::Item> DataStore::list() const
{
    QList<Item> out;
    for (int i = 0; i < m_dirs.size(); ++i) {
        const QString files = filesDir(m_dirs[i].path);
        walk(files, QString(), [&](const QString &rel, const struct stat &st) {
            if (route(rel) != i)
                return;
            Item it;
            it.path = rel;
            it.dir = m_dirs[i].path;
            it.type = S_ISDIR(st.st_mode) ? EntryType::Dir : S_ISLNK(st.st_mode) ? EntryType::Link : EntryType::File;
            it.size = S_ISREG(st.st_mode) ? st.st_size : 0;
            out.append(it);
        });
        for (const QString &p : readDeleted(m_dirs[i].path)) {
            if (route(p) != i)
                continue;
            Item it;
            it.path = p;
            it.dir = m_dirs[i].path;
            it.deleted = true;
            out.append(it);
        }
    }
    return out;
}

} // namespace tb
