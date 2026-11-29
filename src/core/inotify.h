// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QHash>
#include <QList>
#include <QSet>
#include <QStringList>
#include <QString>
#include <functional>

namespace tb {

// Thin wrapper over one inotify fd (non-blocking, close-on-exec).
class Inotify {
public:
    struct Event {
        int wd;
        quint32 mask;
        QString name;
    };
    Inotify();
    ~Inotify();
    Inotify(const Inotify &) = delete;
    Inotify &operator=(const Inotify &) = delete;

    bool isValid() const { return m_fd >= 0; }
    int fd() const { return m_fd; }
    // Returns the watch descriptor, or -1 (errno set).
    int addWatch(const QString &path, quint32 mask);
    void removeWatch(int wd);
    // Reads all pending events (non-blocking).
    QList<Event> read();

private:
    int m_fd = -1;
};

// Recursive watch of a work dir, for live checkpoints. It only tells whether
// something relevant happened; the checkpoint itself does a full diff.
class TreeWatcher {
public:
    // `ignored(rel)` filters paths (exclude globs, external paths). `watch`:
    // folders to watch (checkpointWatch), empty = all; folders on the way to
    // them are watched only for new subfolders.
    explicit TreeWatcher(std::function<bool(const QString &)> ignored = {}, const QStringList &watch = {});

    // How `rel` (a folder) stands to the patterns: None (not watched),
    // Partial (may contain a match) or Full (a match or below one). Patterns
    // are anchored at the root, matched per component, ** = any depth.
    enum Coverage { None, Partial, Full };
    static Coverage coverage(const QStringList &patterns, const QString &rel);
    int watchCount() const { return int(m_dirs.size()); }

    // false: inotify unavailable or watch limit reached; the caller falls back
    // to periodic full diffs (`degraded()` explains why).
    bool start(const QString &root);
    int fd() const { return m_in.fd(); }
    bool degraded() const { return m_degraded; }
    QString degradedReason() const { return m_reason; }

    // Processes pending events. Returns true if a checkpoint should be
    // scheduled. *overflow is set on IN_Q_OVERFLOW (events were lost).
    bool process(bool *overflow);

private:
    void addRecursive(const QString &rel);
    void degrade(const QString &why);

    Inotify m_in;
    QString m_root;
    QHash<int, QString> m_dirs;  // wd -> rel dir
    QSet<int> m_partial;         // wds of folders on the way to `watch`
    QStringList m_watch;
    std::function<bool(const QString &)> m_ignored;
    bool m_degraded = false;
    QString m_reason;
};

} // namespace tb
