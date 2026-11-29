// SPDX-License-Identifier: EUPL-1.2
#include "inotify.h"
#include "util.h"
#include "glob.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

Inotify::Inotify() { m_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC); }

Inotify::~Inotify()
{
    if (m_fd >= 0)
        ::close(m_fd);
}

int Inotify::addWatch(const QString &path, quint32 mask)
{
    if (m_fd < 0)
        return -1;
    return inotify_add_watch(m_fd, enc(path).constData(), mask);
}

void Inotify::removeWatch(int wd)
{
    if (m_fd >= 0)
        inotify_rm_watch(m_fd, wd);
}

QList<Inotify::Event> Inotify::read()
{
    QList<Event> out;
    if (m_fd < 0)
        return out;
    alignas(struct inotify_event) char buf[64 * 1024];
    for (;;) {
        const ssize_t n = ::read(m_fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        for (char *p = buf; p < buf + n;) {
            auto *ev = reinterpret_cast<struct inotify_event *>(p);
            out.append({ev->wd, ev->mask, ev->len ? dec(ev->name) : QString()});
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
    return out;
}

static constexpr quint32 kWayMask = IN_CREATE | IN_MOVED_TO | IN_ONLYDIR | IN_DONT_FOLLOW;
static constexpr quint32 kTreeMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE
                                     | IN_ATTRIB | IN_DELETE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK;

TreeWatcher::TreeWatcher(std::function<bool(const QString &)> ignored, const QStringList &watch)
    : m_ignored(std::move(ignored))
{
    for (QString p : watch) {
        while (p.startsWith(QLatin1String("./")))
            p.remove(0, 2);
        while (p.endsWith(QLatin1Char('/')))
            p.chop(1);
        if (!p.isEmpty())
            m_watch << p;
    }
}

static TreeWatcher::Coverage coverFrom(const QStringList &pc, int pi, const QStringList &rc, int ri)
{
    if (pi == pc.size())
        return TreeWatcher::Full;
    if (ri == rc.size()) {
        for (int i = pi; i < pc.size(); ++i)
            if (pc[i] != QLatin1String("**"))
                return TreeWatcher::Partial;
        return TreeWatcher::Full;
    }
    if (pc[pi] == QLatin1String("**"))
        return qMax(coverFrom(pc, pi + 1, rc, ri), coverFrom(pc, pi, rc, ri + 1));
    return globMatch(pc[pi], rc[ri]) ? coverFrom(pc, pi + 1, rc, ri + 1) : TreeWatcher::None;
}

TreeWatcher::Coverage TreeWatcher::coverage(const QStringList &patterns, const QString &rel)
{
    if (patterns.isEmpty())
        return Full;
    const QStringList rc = rel.isEmpty() ? QStringList() : rel.split(QLatin1Char('/'));
    Coverage best = None;
    for (const QString &p : patterns) {
        best = qMax(best, coverFrom(p.split(QLatin1Char('/'), Qt::SkipEmptyParts), 0, rc, 0));
        if (best == Full)
            break;
    }
    return best;
}

void TreeWatcher::degrade(const QString &why)
{
    if (!m_degraded) {
        m_degraded = true;
        m_reason = why;
    }
}

bool TreeWatcher::start(const QString &root)
{
    m_root = root;
    if (!m_in.isValid()) {
        degrade(QStringLiteral("inotify unavailable: %1").arg(dec(strerror(errno))));
        return false;
    }
    addRecursive(QString());
    return !m_degraded;
}

void TreeWatcher::addRecursive(const QString &rel)
{
    if (m_degraded)
        return;
    if (!rel.isEmpty() && m_ignored && m_ignored(rel))
        return;
    const Coverage cov = coverage(m_watch, rel);
    if (cov == None)
        return;
    const QString full = rel.isEmpty() ? m_root : m_root + QLatin1Char('/') + rel;
    // Folders on the way to the watched ones: only new subfolders matter.
    const int wd = m_in.addWatch(full, cov == Full ? kTreeMask : kWayMask);
    if (wd < 0) {
        if (errno == ENOSPC)
            degrade(QStringLiteral("inotify watch limit reached (fs.inotify.max_user_watches); "
                                   "falling back to periodic checkpoints"));
        else if (errno != ENOENT && errno != ENOTDIR)
            degrade(QStringLiteral("inotify_add_watch %1: %2").arg(full, dec(strerror(errno))));
        return;
    }
    m_dirs.insert(wd, rel);
    if (cov == Partial)
        m_partial.insert(wd);
    else
        m_partial.remove(wd);
    DIR *d = opendir(enc(full).constData());
    if (!d)
        return;
    QStringList subs;
    while (struct dirent *de = readdir(d)) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        bool isDir = de->d_type == DT_DIR;
        if (de->d_type == DT_UNKNOWN) {
            struct stat st;
            isDir = fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
        }
        if (isDir)
            subs << dec(de->d_name);
    }
    closedir(d);
    for (const QString &s : subs)
        addRecursive(rel.isEmpty() ? s : rel + QLatin1Char('/') + s);
}

bool TreeWatcher::process(bool *overflow)
{
    bool relevant = false;
    for (const Inotify::Event &ev : m_in.read()) {
        if (ev.mask & IN_Q_OVERFLOW) {
            if (overflow)
                *overflow = true;
            relevant = true;
            continue;
        }
        if (ev.mask & IN_IGNORED) {
            m_dirs.remove(ev.wd);
            m_partial.remove(ev.wd);
            continue;
        }
        const auto it = m_dirs.constFind(ev.wd);
        if (it == m_dirs.constEnd())
            continue;
        if (ev.mask & IN_DELETE_SELF)
            continue;
        const QString rel = it->isEmpty() ? ev.name : *it + QLatin1Char('/') + ev.name;
        if (m_ignored && m_ignored(rel))
            continue;
        if (m_partial.contains(ev.wd)) {
            // On the way to a watched folder: only new folders count, and
            // they matter only when they are (or lead to) one.
            if ((ev.mask & IN_ISDIR) && (ev.mask & (IN_CREATE | IN_MOVED_TO))) {
                if (coverage(m_watch, rel) == Full)
                    relevant = true;
                addRecursive(rel);
            }
            continue;
        }
        relevant = true;
        // New directories (created or moved in) get watches, including
        // whatever was created inside before the watch was added; the
        // checkpoint's full diff catches those files.
        if ((ev.mask & IN_ISDIR) && (ev.mask & (IN_CREATE | IN_MOVED_TO)))
            addRecursive(rel);
    }
    return relevant;
}

} // namespace tb
