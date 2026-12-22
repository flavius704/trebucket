// SPDX-License-Identifier: EUPL-1.2
#include "manifest.h"
#include "glob.h"
#include "hash.h"
#include "util.h"

#include <QFile>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

static QByteArray escape(const QString &s)
{
    QByteArray out;
    for (char c : s.toUtf8()) {
        if (c == '\\')
            out += "\\\\";
        else if (c == '\t')
            out += "\\t";
        else if (c == '\n')
            out += "\\n";
        else
            out += c;
    }
    return out;
}

static QString unescape(const QByteArray &b)
{
    QByteArray out;
    for (int i = 0; i < b.size(); ++i) {
        if (b[i] == '\\' && i + 1 < b.size()) {
            const char n = b[++i];
            out += n == 't' ? '\t' : n == 'n' ? '\n' : n;
        } else {
            out += b[i];
        }
    }
    return QString::fromUtf8(out);
}

static void writeEntries(QByteArray &out, char tag, const QMap<QString, Entry> &m)
{
    for (auto it = m.begin(); it != m.end(); ++it) {
        const Entry &e = it.value();
        out += tag;
        out += '\t';
        out += char(e.type);
        out += '\t';
        out += QByteArray::number(e.mode, 8);
        out += '\t';
        out += QByteArray::number(e.size);
        out += '\t';
        out += QByteArray::number(e.mtimeNs);
        out += '\t';
        out += escape(QString::fromUtf8(e.hash));
        out += '\t';
        out += escape(it.key());
        out += '\n';
    }
}

bool Manifest::save(const QString &path, QString *err) const
{
    QByteArray out = "trebucket-manifest 1\n";
    writeEntries(out, 'C', current);
    writeEntries(out, 'O', original);
    return atomicWrite(path, out, err);
}

std::optional<Manifest> Manifest::load(const QString &path, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("cannot read %1").arg(path);
        return std::nullopt;
    }
    const QByteArray all = f.readAll();
    const QList<QByteArray> lines = all.split('\n');
    if (lines.isEmpty() || lines.first() != "trebucket-manifest 1") {
        if (err)
            *err = QStringLiteral("%1: not a manifest").arg(path);
        return std::nullopt;
    }
    Manifest m;
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray &l = lines.at(i);
        if (l.isEmpty())
            continue;
        const QList<QByteArray> f7 = l.split('\t');
        if (f7.size() != 7 || f7[1].size() != 1 || !strchr("fdl", f7[1][0])) {
            if (err)
                *err = QStringLiteral("%1: bad line %2").arg(path).arg(i + 1);
            return std::nullopt;
        }
        Entry e;
        e.type = EntryType(f7[1][0]);
        e.mode = f7[2].toUInt(nullptr, 8);
        e.size = f7[3].toLongLong();
        e.mtimeNs = f7[4].toLongLong();
        e.hash = unescape(f7[5]).toUtf8();
        const QString p = unescape(f7[6]);
        (f7[0] == "O" ? m.original : m.current).insert(p, e);
    }
    return m;
}

bool IgnoreRules::ignored(const QString &rel) const
{
    for (const QString &x : external) {
        const QString e = x.endsWith(QLatin1Char('/')) ? x.chopped(1) : x;
        if (rel == e || rel.startsWith(e + QLatin1Char('/')))
            return true;
    }
    return globMatchAny(exclude, rel);
}

int DiffResult::count(Change::Kind k) const
{
    int n = 0;
    for (const Change &c : changes)
        n += c.kind == k;
    return n;
}

static Entry fromStat(const struct stat &st)
{
    Entry e;
    e.mode = st.st_mode & 07777;
    e.mtimeNs = qint64(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    if (S_ISDIR(st.st_mode)) {
        e.type = EntryType::Dir;
    } else if (S_ISLNK(st.st_mode)) {
        e.type = EntryType::Link;
        e.size = st.st_size;
    } else {
        e.type = EntryType::File;
        e.size = st.st_size;
    }
    return e;
}

std::optional<Entry> scanPath(const QString &full, bool hash, QString *err)
{
    struct stat st;
    if (lstat(enc(full).constData(), &st) != 0) {
        if (err)
            *err = QStringLiteral("%1: %2").arg(full, dec(strerror(errno)));
        return std::nullopt;
    }
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
        if (err)
            *err = QStringLiteral("%1: not a regular file, directory or symlink").arg(full);
        return std::nullopt;
    }
    Entry e = fromStat(st);
    if (e.type == EntryType::Link) {
        char buf[4096];
        const ssize_t n = readlink(enc(full).constData(), buf, sizeof(buf));
        e.hash = n > 0 ? QByteArray(buf, int(n)) : QByteArray();
    } else if (e.type == EntryType::File && hash) {
        e.hash = hashFile(full, err);
        if (e.hash.isEmpty())
            return std::nullopt;
    }
    return e;
}

namespace {
struct Walker {
    QString root;
    const Manifest &m;
    const IgnoreRules &ignore;
    DiffResult &out;
    QSet<QString> seen;
    QStringList unread;   // what could not be looked at ("" for the root)

    // What could not be read is unknown, not gone.
    bool unknown(const QString &p) const
    {
        for (const QString &u : unread)
            if (u.isEmpty() || p == u || (p.startsWith(u) && p.at(u.size()) == QLatin1Char('/')))
                return true;
        return false;
    }

    void walk(const QString &rel)
    {
        const QString dirPath = rel.isEmpty() ? root : root + QLatin1Char('/') + rel;
        DIR *d = opendir(enc(dirPath).constData());
        if (!d) {
            if (errno == ENOENT && !rel.isEmpty()) {
                seen.remove(rel);   // deleted since its parent was read
                return;
            }
            out.errors << QStringLiteral("cannot read %1: %2").arg(dirPath, dec(strerror(errno)));
            unread << rel;
            return;
        }
        QStringList subdirs;
        for (;;) {
            errno = 0;
            const struct dirent *de = readdir(d);
            if (!de) {
                if (errno != 0) {
                    out.errors << QStringLiteral("cannot read %1: %2").arg(dirPath, dec(strerror(errno)));
                    unread << rel;
                }
                break;
            }
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            const QString name = dec(de->d_name);
            const QString p = rel.isEmpty() ? name : rel + QLatin1Char('/') + name;
            if (ignore.ignored(p))
                continue;
            struct stat st;
            if (fstatat(::dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno != ENOENT) {
                    out.errors << QStringLiteral("cannot stat %1: %2").arg(p, dec(strerror(errno)));
                    unread << p;
                }
                continue;
            }
            if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
                continue;  // sockets, fifos: never saved
            seen.insert(p);
            visit(p, st);
            if (S_ISDIR(st.st_mode))
                subdirs.append(p);
        }
        closedir(d);
        for (const QString &s : subdirs)
            walk(s);
    }

    void visit(const QString &p, const struct stat &st)
    {
        Entry now = fromStat(st);
        const auto it = m.current.constFind(p);
        const QString full = root + QLatin1Char('/') + p;
        if (it == m.current.constEnd()) {
            QString err;
            auto e = scanPath(full, true, &err);
            if (!e) {
                out.errors << err;
                return;
            }
            out.changes.append({Change::New, p, e->type});
            out.scanned.insert(p, *e);
            return;
        }
        const Entry &was = it.value();
        if (was.type != now.type) {
            QString err;
            auto e = scanPath(full, true, &err);
            if (!e) {
                out.errors << err;
                return;
            }
            out.changes.append({Change::Deleted, p, was.type});
            out.changes.append({Change::New, p, e->type});
            out.scanned.insert(p, *e);
            return;
        }
        switch (now.type) {
        case EntryType::Dir:
            return;
        case EntryType::Link: {
            auto e = scanPath(full, false);
            if (e && e->hash != was.hash) {
                out.changes.append({Change::Changed, p, EntryType::Link});
                out.scanned.insert(p, *e);
            }
            return;
        }
        case EntryType::File: {
            if (now.size == was.size && now.mtimeNs == was.mtimeNs && now.mode == was.mode)
                return;
            if (now.size == was.size && now.mtimeNs == was.mtimeNs) {
                // Only the mode changed: same content, record it.
                Entry e = now;
                e.hash = was.hash;
                out.changes.append({Change::Changed, p, EntryType::File});
                out.scanned.insert(p, e);
                return;
            }
            QString err;
            auto e = scanPath(full, true, &err);
            if (!e) {
                out.errors << err;
                return;
            }
            if (e->hash == was.hash && e->size == was.size && e->mode == was.mode) {
                out.touched << p;  // re-saved identical content
                out.scanned.insert(p, *e);
            } else {
                out.changes.append({Change::Changed, p, EntryType::File});
                out.scanned.insert(p, *e);
            }
            return;
        }
        }
    }
};
} // namespace

DiffResult diffTree(const QString &root, const Manifest &m, const IgnoreRules &ignore)
{
    DiffResult out;
    Walker w{root, m, ignore, out, {}, {}};
    w.walk(QString());
    QList<Change> deleted;
    for (auto it = m.current.begin(); it != m.current.end(); ++it) {
        if (w.seen.contains(it.key()) || w.unknown(it.key()) || ignore.ignored(it.key()))
            continue;
        deleted.append({Change::Deleted, it.key(), it.value().type});
    }
    // Deletions first (deepest first), then additions/changes parents first.
    std::sort(deleted.begin(), deleted.end(), [](const Change &a, const Change &b) { return a.path > b.path; });
    QList<Change> rest;
    QList<Change> typeSwitchDeletes;
    for (const Change &c : out.changes)
        (c.kind == Change::Deleted ? typeSwitchDeletes : rest).append(c);
    std::sort(rest.begin(), rest.end(), [](const Change &a, const Change &b) { return a.path < b.path; });
    out.changes = deleted + typeSwitchDeletes + rest;
    return out;
}

void applyDiffToManifest(Manifest &m, const DiffResult &d)
{
    for (const Change &c : d.changes)
        if (c.kind == Change::Deleted)
            m.current.remove(c.path);
    for (auto it = d.scanned.begin(); it != d.scanned.end(); ++it)
        m.current.insert(it.key(), it.value());
}

} // namespace tb
