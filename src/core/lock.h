// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QList>
#include <QString>
#include <memory>
#include <optional>
#include <vector>

namespace tb {

// RAII flock() on a file. Exclusive, blocking (with timeout) or non-blocking.
class FileLock {
public:
    static std::unique_ptr<FileLock> acquire(const QString &path, int timeoutMs, QString *err = nullptr);
    ~FileLock();
    int fd() const { return m_fd; }
private:
    explicit FileLock(int fd) : m_fd(fd) {}
    int m_fd;
};

// Lock that serialises read-modify-write of one file (library.json,
// trebucket.json). Lives in the runtime dir, keyed by the file's path.
std::unique_ptr<FileLock> lockForWrite(const QString &file, QString *err = nullptr);

struct RunInfo {
    QString version;
    QString profile;     // whose session; empty without profiles (or folder mode)
    qint64 pid = 0;
    QString started;
    QString host;        // hostname of the machine holding it
    QString machine;     // its machine id
    qint64 beat = 0;     // last heartbeat, seconds since the epoch
    bool remote = false; // held from another machine
    // " on HOST" for a remote holder, else empty: for messages.
    QString where() const;
};

// The run lock on <game folder>/.trebucket.lock, or .trebucket.<profile>.lock
// for a profile's archive-mode session (profiles.h): one version of a game
// runs at a time for a profile (for everyone in folder mode, or without
// profiles), also across machines sharing the library:
//  - on this machine, flock() decides; the kernel drops it when the holder
//    dies;
//  - the file also names the holder's machine and carries a heartbeat,
//    rewritten every kBeatSeconds while held. Another machine's lock counts
//    while its heartbeat is younger than kStaleSeconds, so a machine that
//    crashed or lost the share frees the game after two minutes. Clocks
//    must roughly agree (NTP).
// On a network filesystem the claim is read back after a moment, so two
// machines starting at once do not both win.
class RunLock {
public:
    static constexpr int kBeatSeconds = 30;
    static constexpr int kStaleSeconds = 120;

    // Fails with "Version X is running[ on HOST]" when held by someone else.
    static std::unique_ptr<RunLock> acquire(const QString &gameFolder, const QString &version, QString *err,
                                            const QString &profile = QString());
    // Returns who holds the lock, if anyone (here or on another machine).
    static std::optional<RunInfo> probe(const QString &gameFolder, const QString &profile = QString());
    // Every holder of any of the game's run locks (any profile).
    static QList<RunInfo> probeAll(const QString &gameFolder);
    static QString path(const QString &gameFolder, const QString &profile = QString());
    // True once another machine has taken the lock over (this one's
    // heartbeat went stale, e.g. while suspended). The holder keeps running,
    // but no longer owns the game.
    bool lost() const;
    QString lostTo() const;  // the host that took it, once lost()
    ~RunLock();

    // For tests: this machine's id and the clock, both replaceable.
    static void setIdentityForTest(const QString &host, const QString &machine);
    static void setBeatIntervalForTest(int ms);
private:
    struct Beat;
    explicit RunLock(int fd);
    int m_fd;
    std::unique_ptr<Beat> m_beat;
};

// One session of a game per machine: its Wine prefix and kept builds are
// this machine's, shared by the profiles. A flock() in the runtime dir,
// taken without waiting; held by every session and by what changes the
// prefix.
std::unique_ptr<FileLock> lockGameHere(const QString &gameFolder, QString *err = nullptr);

// Who stops a new session of the game here that would take the run lock of
// `lockProfile` (empty for folder mode or without profiles): that lock's
// holder, here or elsewhere, or any session of the game on this machine.
std::optional<RunInfo> launchBlocker(const QString &gameFolder, const QString &lockProfile);

// Every run lock of the game (the shared one and each profile's in
// profiles.json), for what changes the game for everyone (convert). Fails
// when any is held.
std::vector<std::unique_ptr<RunLock>> lockWholeGame(const QString &gameFolder, const QString &what, QString *err);

} // namespace tb
