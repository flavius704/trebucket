// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QList>
#include <QString>
#include <QStringList>
#include <sys/types.h>

namespace tb {

struct SpawnSpec {
    QStringList argv;           // argv[0] is looked up in PATH if it has no '/'
    QString workingDir;         // empty = inherit
    QStringList env;            // full environment (KEY=VALUE); empty = inherit
    int stdoutFd = -1;          // -1 = inherit
    int stderrFd = -1;          // -1 = inherit; may equal stdoutFd
    bool newSession = true;     // setsid(): no controlling terminal, own group
    // Signals that start out blocked in the child (pending ones wait for it),
    // for a program that reads them through a signalfd: a signal sent before
    // its main() has set that up would otherwise kill it.
    QList<int> blockedSignals;
    // A network namespace of its own (with a user namespace, so no root is
    // needed) that has only loopback, up: the program and all it starts
    // reach neither the internet nor the LAN. Unix sockets with a path
    // (Wayland, X, PipeWire, D-Bus) still work; abstract ones do not. If the
    // system does not allow it the spawn fails, it never runs connected.
    bool noNetwork = false;
};

// fork/exec without a shell. Stdin is /dev/null. In the child the signal
// mask is cleared (apart from blockedSignals), SIGPIPE/SIGHUP/SIGINT/SIGTERM are reset to default and
// every fd above 2 is closed (and with noNetwork it is cut off the network). Exec failures are reported through a pipe, so
// a missing executable fails here instead of in the child.
pid_t spawnProcess(const SpawnSpec &spec, QString *err);

// A process as /proc lists it.
struct ProcInfo {
    pid_t pid = 0;
    pid_t ppid = 0;
    uid_t uid = 0;            // owner of its /proc entry (the effective uid)
    quint64 startTicks = 0;   // start time, clock ticks since boot
};
QList<ProcInfo> listProcesses();
// 0 when the process is gone.
quint64 processStartTicks(pid_t pid);
// What patterns are matched against: the executable's path, argv[0] with
// backslashes as / (Wine puts the Windows path there) and the name
// (/proc/<pid>/comm). Empty when the process is gone or not readable.
QStringList processNames(pid_t pid);
bool processMatches(pid_t pid, const QStringList &globs);
// Short name for logs: the first of processNames that matches `globs`, else
// the last component of argv[0], else the name.
QString processLabel(pid_t pid, const QStringList &globs = {});

// All processes whose parent chain leads to `root` (not `root` itself), read
// from /proc.
QList<pid_t> descendantsOf(pid_t root);
// Sends `sig` to every descendant of the calling process. Returns how many.
int signalDescendants(int sig);

// Path of the running executable (/proc/self/exe).
QString selfExecutable();

// The folder it is in; empty if unknown. Unlike
// QCoreApplication::applicationDirPath() it works in the session
// supervisor, which has no application object.
QString selfDir();

// Exit status text: "exit code 3", "killed by signal 9 (Killed)".
QString describeWaitStatus(int status);

} // namespace tb
