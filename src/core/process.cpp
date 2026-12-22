// SPDX-License-Identifier: EUPL-1.2
#include "process.h"
#include "settings.h"
#include "util.h"
#include "glob.h"

#include <QFileInfo>
#include <QDir>
#include <QHash>
#include <QSet>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace tb {

// Stages the child reports through the error pipe.
enum SpawnStage { StageDevNull = 1, StageChdir = 2, StageExec = 3, StageUnshare = 4, StageIdMap = 5, StageLoopback = 6 };

// Writes all of `data` to `path` (child side: async-signal-safe calls only).
static bool writeProcFile(const char *path, const char *data)
{
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const size_t len = strlen(data);
    const ssize_t n = ::write(fd, data, len);
    const int e = errno;
    ::close(fd);
    errno = e;
    return n == ssize_t(len);
}

// Child side: a user and a network namespace of its own, this user mapped
// to itself, loopback up. Returns the failing stage, or 0.
static int enterNoNetwork(const char *uidMap, const char *gidMap)
{
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0)
        return StageUnshare;
    if (!writeProcFile("/proc/self/setgroups", "deny") || !writeProcFile("/proc/self/uid_map", uidMap)
        || !writeProcFile("/proc/self/gid_map", gidMap))
        return StageIdMap;
    const int s = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return StageLoopback;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, "lo", 3);
    bool ok = ioctl(s, SIOCGIFFLAGS, &ifr) == 0;
    if (ok) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        ok = ioctl(s, SIOCSIFFLAGS, &ifr) == 0;
    }
    const int e = errno;
    ::close(s);
    errno = e;
    return ok ? 0 : StageLoopback;
}

static QString noNetworkError(int stage, int err)
{
    const QString why = dec(strerror(err));
    switch (stage) {
    case StageUnshare:
        // EPERM/ENOSPC/EINVAL: user namespaces off (a sysctl, AppArmor, a
        // seccomp filter, CONFIG_USER_NS=n) or already nested too deep.
        return QStringLiteral("cannot cut the game off the network: creating a user and network namespace failed (%1); "
                              "this system does not let unprivileged programs create them (CONFIG_USER_NS and "
                              "CONFIG_NET_NS in the kernel, sysctl kernel.unprivileged_userns_clone or "
                              "user.max_user_namespaces, an AppArmor restriction)")
            .arg(why);
    case StageIdMap:
        return QStringLiteral("cannot cut the game off the network: mapping the user into its namespace failed (%1)").arg(why);
    default:
        return QStringLiteral("cannot cut the game off the network: bringing loopback up failed (%1)").arg(why);
    }
}

static void closeFrom(int lowest)
{
#ifdef SYS_close_range
    if (syscall(SYS_close_range, (unsigned)lowest, ~0U, 0) == 0)
        return;
#endif
    const long max = sysconf(_SC_OPEN_MAX);
    for (long fd = lowest; fd < (max > 0 ? max : 4096); ++fd)
        ::close(int(fd));
}

pid_t spawnProcess(const SpawnSpec &spec, QString *err)
{
    // Every game, hook and runner comes through here: the last line of
    // defence, whatever the callers above it check.
    if (!codeExecutionAllowed()) {
        if (err)
            *err = codeExecutionRefusal();
        return -1;
    }
    if (spec.argv.isEmpty() || spec.argv.first().isEmpty()) {
        if (err)
            *err = QStringLiteral("empty command");
        return -1;
    }
    QString program = spec.argv.first();
    if (!program.contains(QLatin1Char('/'))) {
        const QString found = findExecutable(program);
        if (found.isEmpty()) {
            if (err)
                *err = QStringLiteral("%1: command not found").arg(program);
            return -1;
        }
        program = found;
    }

    // Everything the child needs is prepared before fork().
    const QByteArray prog = enc(program);
    std::vector<QByteArray> argStore, envStore;
    for (const QString &a : spec.argv)
        argStore.push_back(enc(a));
    std::vector<char *> argv;
    for (auto &a : argStore)
        argv.push_back(a.data());
    argv.push_back(nullptr);
    std::vector<char *> envp;
    if (!spec.env.isEmpty()) {
        for (const QString &e : spec.env)
            envStore.push_back(enc(e));
        for (auto &e : envStore)
            envp.push_back(e.data());
        envp.push_back(nullptr);
    }
    const QByteArray cwd = enc(spec.workingDir);
    char uidMap[48], gidMap[48];
    snprintf(uidMap, sizeof(uidMap), "%u %u 1\n", unsigned(getuid()), unsigned(getuid()));
    snprintf(gidMap, sizeof(gidMap), "%u %u 1\n", unsigned(getgid()), unsigned(getgid()));
    const bool noNetwork = spec.noNetwork;
    sigset_t childMask;
    sigemptyset(&childMask);
    for (int s : spec.blockedSignals)
        sigaddset(&childMask, s);

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        if (err)
            *err = QStringLiteral("pipe: %1").arg(dec(strerror(errno)));
        return -1;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        const int e = errno;
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        if (err)
            *err = QStringLiteral("fork: %1").arg(dec(strerror(e)));
        return -1;
    }
    if (pid == 0) {
        // Child: async-signal-safe calls only.
        auto fail = [&](int stage) {
            int msg[2] = {stage, errno};
            (void)!::write(pipefd[1], msg, sizeof(msg));
            _exit(127);
        };
        sigprocmask(SIG_SETMASK, &childMask, nullptr);
        for (int s : {SIGPIPE, SIGHUP, SIGINT, SIGTERM, SIGCHLD, SIGQUIT})
            signal(s, SIG_DFL);
        if (spec.newSession)
            setsid();
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull < 0)
            fail(StageDevNull);
        dup2(devnull, 0);
        if (spec.stdoutFd >= 0)
            dup2(spec.stdoutFd, 1);
        if (spec.stderrFd >= 0)
            dup2(spec.stderrFd, 2);
        // Keep the error pipe (close-on-exec) at fd 3, close everything else.
        if (pipefd[1] != 3) {
            if (dup3(pipefd[1], 3, O_CLOEXEC) < 0)
                _exit(127);
            pipefd[1] = 3;
        }
        closeFrom(4);
        if (noNetwork)
            if (const int stage = enterNoNetwork(uidMap, gidMap))
                fail(stage);
        if (!cwd.isEmpty() && chdir(cwd.constData()) != 0)
            fail(StageChdir);
        if (envp.empty())
            execv(prog.constData(), argv.data());
        else
            execve(prog.constData(), argv.data(), envp.data());
        fail(StageExec);
    }
    ::close(pipefd[1]);
    int msg[2];
    ssize_t n;
    do {
        n = ::read(pipefd[0], msg, sizeof(msg));
    } while (n < 0 && errno == EINTR);   // a signal here must not hide a failed exec
    ::close(pipefd[0]);
    if (n == sizeof(msg)) {
        int st;
        waitpid(pid, &st, 0);
        if (err)
            *err = msg[0] == StageChdir ? QStringLiteral("cannot enter %1: %2").arg(spec.workingDir, dec(strerror(msg[1])))
                 : msg[0] >= StageUnshare ? noNetworkError(msg[0], msg[1])
                                          : QStringLiteral("cannot start %1: %2").arg(program, dec(strerror(msg[1])));
        return -1;
    }
    return pid;
}

static bool readStat(long pid, int fd, ProcInfo *out)
{
    char buf[1024];
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    if (n <= 0)
        return false;
    buf[n] = 0;
    // "pid (comm) state ppid ..." - comm may contain spaces and ')'.
    const char *p = strrchr(buf, ')');
    if (!p)
        return false;
    char state;
    long ppid;
    unsigned long long start = 0;
    if (sscanf(p + 1, " %c %ld %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu", &state,
               &ppid, &start)
        < 2)
        return false;
    struct stat st;
    out->pid = pid_t(pid);
    out->ppid = pid_t(ppid);
    out->uid = fstat(fd, &st) == 0 ? st.st_uid : uid_t(-1);
    out->startTicks = start;
    return true;
}

QList<ProcInfo> listProcesses()
{
    QList<ProcInfo> out;
    DIR *d = opendir("/proc");
    if (!d)
        return out;
    while (struct dirent *de = readdir(d)) {
        char *end;
        const long pid = strtol(de->d_name, &end, 10);
        if (*end || pid <= 0)
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ProcInfo pi;
        if (readStat(pid, fd, &pi))
            out << pi;
        ::close(fd);
    }
    closedir(d);
    return out;
}

quint64 processStartTicks(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/stat", long(pid));
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ProcInfo pi;
    const bool ok = readStat(pid, fd, &pi);
    ::close(fd);
    return ok ? pi.startTicks : 0;
}

static QByteArray readSmall(const char *path)
{
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    QByteArray out;
    char buf[4096];
    ssize_t n;
    while (out.size() < 65536 && (n = ::read(fd, buf, sizeof(buf))) > 0)
        out.append(buf, n);
    ::close(fd);
    return out;
}

QStringList processNames(pid_t pid)
{
    QStringList out;
    char path[64];
    char buf[4096];
    snprintf(path, sizeof(path), "/proc/%ld/exe", long(pid));
    const ssize_t n = readlink(path, buf, sizeof(buf) - 1);
    if (n > 0) {
        QString exe = dec(QByteArray(buf, int(n)));
        if (exe.endsWith(QLatin1String(" (deleted)")))
            exe.chop(10);
        out << exe;
    }
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", long(pid));
    const QByteArray cmd = readSmall(path);
    const QByteArray argv0 = cmd.left(cmd.indexOf('\0') < 0 ? cmd.size() : cmd.indexOf('\0'));
    if (!argv0.isEmpty())
        out << dec(argv0).replace(QLatin1Char('\\'), QLatin1Char('/'));
    snprintf(path, sizeof(path), "/proc/%ld/comm", long(pid));
    const QByteArray comm = readSmall(path).trimmed();
    if (!comm.isEmpty())
        out << dec(comm);
    out.removeDuplicates();
    return out;
}

bool processMatches(pid_t pid, const QStringList &globs)
{
    if (globs.isEmpty())
        return false;
    for (const QString &n : processNames(pid))
        if (globMatchAny(globs, n))
            return true;
    return false;
}

QString processLabel(pid_t pid, const QStringList &globs)
{
    // The name that matched, so a script run by an interpreter shows as the
    // script rather than as sh or python.
    for (const QString &n : globs.isEmpty() ? QStringList() : processNames(pid))
        if (globMatchAny(globs, n))
            return QStringLiteral("%1 (pid %2)").arg(n.mid(n.lastIndexOf(QLatin1Char('/')) + 1)).arg(pid);
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", long(pid));
    QByteArray a = readSmall(path);
    a = a.left(a.indexOf('\0') < 0 ? a.size() : a.indexOf('\0'));
    if (a.isEmpty()) {
        snprintf(path, sizeof(path), "/proc/%ld/comm", long(pid));
        a = readSmall(path).trimmed();
    }
    QString s = dec(a).replace(QLatin1Char('\\'), QLatin1Char('/'));
    s = s.mid(s.lastIndexOf(QLatin1Char('/')) + 1);
    return s.isEmpty() ? QStringLiteral("pid %1").arg(pid) : QStringLiteral("%1 (pid %2)").arg(s).arg(pid);
}

QList<pid_t> descendantsOf(pid_t root)
{
    QHash<pid_t, QList<pid_t>> children;
    for (const ProcInfo &p : listProcesses())
        children[p.ppid].append(p.pid);
    QList<pid_t> out;
    QList<pid_t> todo{root};
    QSet<pid_t> seen;
    while (!todo.isEmpty()) {
        const pid_t p = todo.takeFirst();
        for (pid_t c : children.value(p)) {
            if (seen.contains(c))
                continue;
            seen.insert(c);
            out << c;
            todo << c;
        }
    }
    return out;
}

int signalDescendants(int sig)
{
    int n = 0;
    for (pid_t p : descendantsOf(getpid()))
        if (::kill(p, sig) == 0)
            ++n;
    return n;
}

QString selfExecutable()
{
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0)
        return QStringLiteral("trebucket");
    const QString exe = QString::fromUtf8(buf, int(n));
    // An upgrade while this runs: the path reads as "<path> (deleted)", and
    // the new binary is at <path>.
    static const QString gone = QStringLiteral(" (deleted)");
    if (exe.endsWith(gone) && !QFileInfo::exists(exe) && QFileInfo(exe.chopped(gone.size())).isExecutable())
        return exe.chopped(gone.size());
    return exe;
}

QString selfDir()
{
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0)
        return QString();
    // A replaced binary reads as "<path> (deleted)": its folder is the same.
    return QFileInfo(QString::fromUtf8(buf, int(n))).absolutePath();
}

QString describeWaitStatus(int status)
{
    if (WIFEXITED(status))
        return QStringLiteral("exit code %1").arg(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return QStringLiteral("killed by signal %1 (%2)").arg(WTERMSIG(status)).arg(dec(strsignal(WTERMSIG(status))));
    return QStringLiteral("status %1").arg(status);
}

} // namespace tb
