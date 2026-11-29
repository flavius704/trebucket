// SPDX-License-Identifier: EUPL-1.2
#include "helper.h"

#include "core/discs.h"
#include "core/padmap.h"
#include "core/padmapper.h"
#include "core/padmerge.h"
#include "core/players.h"
#include "sdlreader.h"
#include "uinput.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QSocketNotifier>
#include <QThread>
#include <QTimer>

#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <linux/input.h>
#include <memory>
#include <optional>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <vector>

namespace tb::pad {

namespace {

constexpr int kPumpMs = 8;

void say(const QString &s)
{
    std::fprintf(stdout, "padmap: %s\n", s.toLocal8Bit().constData());
    std::fflush(stdout);
}

// Who the pads play for: one seat with every pad, or a split game's players
// with their own pads. Each has its own merge, so a player's stick follows
// their own pads only, and either a Mapper on the shared keyboard and mouse
// or a virtual pad; a player with no mapping plays nothing.
struct Seat {
    QString profile, name;
    bool everyPad = false;
    QSet<QString> pads;      // PadDevice::key()
    std::optional<Mapping> mapping;
    std::unique_ptr<Mapper> mapper;
    std::unique_ptr<VirtualPad> pad;
    PadMerge merge;
    GuideChord chord;        // virtual pads: PS + d-pad is the kiosk's volume
    QHash<int, double> axes;

    QString label() const { return name.isEmpty() ? QStringLiteral("everyone") : name; }
};

class Helper : public QObject {
public:
    Helper(const QJsonObject &doc, pid_t supervisor) : m_shared(&m_sink), m_supervisor(supervisor)
    {
        if (doc.contains(QLatin1String("players"))) {
            m_file = doc.value(QLatin1String("file")).toString();
            for (const QJsonValue &x : doc.value(QLatin1String("players")).toArray()) {
                const QJsonObject o = x.toObject();
                auto seat = std::make_unique<Seat>();
                seat->profile = o.value(QLatin1String("profile")).toString();
                seat->name = o.value(QLatin1String("name")).toString();
                if (o.contains(QLatin1String("mapping")))
                    seat->mapping = parse(o.value(QLatin1String("mapping")).toObject());
                m_seats.push_back(std::move(seat));
            }
        } else {
            auto seat = std::make_unique<Seat>();
            seat->everyPad = true;
            seat->mapping = parse(doc);
            m_seats.push_back(std::move(seat));
        }
        m_passthrough = true;
        for (const auto &seat : m_seats) {
            m_passthrough = m_passthrough && seat->mapping && seat->mapping->passthrough && !seat->mapping->virtualPad;
            if (seat->mapping && !seat->mapping->virtualPad)
                seat->mapper = std::make_unique<Mapper>(*seat->mapping, &m_shared);
        }
        m_shared.onDisc = [this](const QString &target, const QString &drive) { changeDisc(target, drive); };
        m_clock.start();
        m_tick.setTimerType(Qt::PreciseTimer);
        m_tick.setInterval(kPumpMs);
        connect(&m_tick, &QTimer::timeout, this, [this] {
            for (const auto &seat : m_seats)
                if (seat->mapper)
                    seat->mapper->tick(m_clock.elapsed());
            updateTicks();
        });
        // The supervisor's PR_SET_PDEATHSIG may have come too early.
        m_parent.setInterval(2000);
        connect(&m_parent, &QTimer::timeout, this, [this] {
            if (getppid() != m_supervisor)
                quit(QStringLiteral("the session ended"));
        });
        m_parent.start();
        connect(&m_reader, &SdlReader::padButton, this, [this](quint32 pad, int b, bool down) {
            if (Seat *seat = m_seatOf.value(pad))
                apply(seat, seat->merge.button(pad, b, down));
        });
        connect(&m_reader, &SdlReader::padAxis, this, [this](quint32 pad, int a, double v) {
            if (Seat *seat = m_seatOf.value(pad))
                apply(seat, seat->merge.axis(pad, a, v));
        });
        connect(&m_reader, &SdlReader::added, this, &Helper::added);
        connect(&m_reader, &SdlReader::removed, this, &Helper::removed);
    }

    bool start(int sfd)
    {
        QString err;
        if (!m_sink.open(&err)) {
            say(err);
            return false;
        }
        int number = 0;
        for (const auto &seat : m_seats) {
            ++number;
            if (!seat->mapping || !seat->mapping->virtualPad)
                continue;
            seat->pad = std::make_unique<VirtualPad>();
            if (!seat->pad->open(number, &err)) {
                say(err);
                return false;
            }
        }
        loadPlayers();
        if (!m_reader.start(&err)) {
            say(QStringLiteral("SDL: ") + err);
            return false;
        }
        m_reader.setInterval(kPumpMs);
        m_signals = new QSocketNotifier(sfd, QSocketNotifier::Read, this);
        connect(m_signals, &QSocketNotifier::activated, this, [this, sfd] {
            struct signalfd_siginfo si;
            while (::read(sfd, &si, sizeof(si)) == sizeof(si)) {
                if (si.ssi_signo == SIGUSR1)
                    setPaused(true);
                else if (si.ssi_signo == SIGUSR2)
                    setPaused(false);
                else if (si.ssi_signo == SIGWINCH)
                    loadPlayers();
                else
                    quit(QString());
            }
        });
        say(QStringLiteral("mapping on%1; waiting for a pad").arg(m_passthrough ? QStringLiteral(" (passthrough)") : QString()));
        return true;
    }

    void quit(const QString &why)
    {
        if (!why.isEmpty())
            say(why);
        for (const auto &seat : m_seats)
            release(seat.get());
        for (const QList<int> &fds : std::as_const(m_grabs))
            for (int fd : fds)
                ::close(fd);
        m_grabs.clear();
        m_seatOf.clear();   // they point into m_seats; a pad event may still come before the loop ends
        m_seats.clear();
        m_sink.close();
        if (m_discThread)
            m_discThread->wait();   // let a disc change finish
        QCoreApplication::exit(0);
    }

private:
    void updateTicks()
    {
        bool want = false;
        for (const auto &seat : m_seats)
            want = want || (seat->mapper && seat->mapper->wantsTicks());
        want = want && !m_paused;
        if (want && !m_tick.isActive())
            m_tick.start();
        else if (!want && m_tick.isActive())
            m_tick.stop();
    }

    void apply(Seat *seat, const QList<PadMerge::Change> &changes)
    {
        const qint64 now = m_clock.elapsed();
        for (const PadMerge::Change &c : changes) {
            if (c.isAxis)
                seat->axes[c.code] = c.value;
            if (m_paused)
                continue;
            if (seat->mapper) {
                if (c.isAxis)
                    seat->mapper->axis(Axis(c.code), c.value, now);
                else
                    seat->mapper->button(Button(c.code), c.value != 0, now);
            } else if (seat->pad) {
                if (c.isAxis)
                    seat->pad->axis(Axis(c.code), c.value);
                else if (const bool kiosks = seat->chord.filter(Button(c.code), c.value != 0); !kiosks || c.code == Guide)
                    seat->pad->button(Button(c.code), c.value != 0);   // PS itself goes on, as before
            }
        }
        if (seat->pad)
            seat->pad->sync();
        updateTicks();
    }

    void release(Seat *seat)
    {
        if (seat->mapper)
            seat->mapper->releaseAll();
        if (seat->pad)
            seat->pad->release();
    }

    void setPaused(bool on)
    {
        if (on == m_paused)
            return;
        m_paused = on;
        for (const auto &seat : m_seats) {
            if (on) {
                release(seat.get());
                continue;
            }
            // Sticks held over the pause count from now; buttons from their
            // next press.
            for (auto it = seat->axes.constBegin(); it != seat->axes.constEnd(); ++it) {
                if (seat->pad)
                    seat->pad->axis(Axis(it.key()), it.value());
                else if (seat->mapper && it.key() != TriggerL && it.key() != TriggerR)
                    seat->mapper->axis(Axis(it.key()), it.value(), m_clock.elapsed());
            }
            if (seat->pad)
                seat->pad->sync();
        }
        updateTicks();
        say(on ? QStringLiteral("paused") : QStringLiteral("resumed"));
    }

    Seat *seatFor(const QString &key) const
    {
        for (const auto &seat : m_seats)
            if (seat->everyPad || seat->pads.contains(key))
                return seat.get();
        return nullptr;
    }

    // Whose pads are whose changed (core/players.h), or it is the start: a
    // pad that moved lets go of what it held for its old player.
    void loadPlayers()
    {
        if (m_file.isEmpty())
            return;
        const QList<Player> players = readPlayers(m_file);
        for (const auto &seat : m_seats)
            for (const Player &p : players)
                if (p.profile == seat->profile)
                    seat->pads = QSet<QString>(p.pads.cbegin(), p.pads.cend());
        for (const PadDevice &d : m_reader.devices()) {
            Seat *now = seatFor(d.key()), *was = m_seatOf.value(d.id);
            if (now == was)
                continue;
            if (was)
                apply(was, was->merge.remove(d.id));
            m_seatOf.insert(d.id, now);
            say(QStringLiteral("%1 now plays for %2").arg(d.name, now ? now->label() : QStringLiteral("nobody")));
        }
    }

    void added(const PadDevice &d)
    {
        QString how = d.hidraw() ? QStringLiteral("hidraw") : QStringLiteral("evdev");
        say(QStringLiteral("pad: %1 (%2:%3, %4 via %5)")
                .arg(d.name)
                .arg(d.vendor, 4, 16, QLatin1Char('0'))
                .arg(d.product, 4, 16, QLatin1Char('0'))
                .arg(d.path, how));
        Seat *seat = seatFor(d.key());
        m_seatOf.insert(d.id, seat);
        if (!seat)
            say(QStringLiteral("%1 belongs to no player here").arg(d.key()));
        else if (!seat->everyPad)
            say(QStringLiteral("it plays for ") + seat->label());
        if (m_passthrough)
            return;
        if (!d.hidraw()) {
            say(QStringLiteral("this pad is read through evdev, so the game sees it too (give hidraw access: "
                               "share/trebucket/udev/install-gamepad-rules.sh)"));
            return;
        }
        QList<int> fds;
        QStringList grabbed, denied;
        for (const QString &node : evdevNodesOfHidraw(d.path)) {
            const int fd = ::open(QFile::encodeName(node).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0 && errno == EACCES) {
                // The seat's uaccess covers the pad's joystick node; a
                // Sony pad's motion sensors and touchpad stay with the
                // input group, and games do not take those for a pad.
                denied << node;
                continue;
            }
            if (fd < 0) {
                say(QStringLiteral("cannot open %1 to hide it from the game: %2").arg(node, QString::fromLocal8Bit(strerror(errno))));
                continue;
            }
            if (ioctl(fd, EVIOCGRAB, 1) != 0) {
                say(QStringLiteral("cannot grab %1: %2").arg(node, QString::fromLocal8Bit(strerror(errno))));
                ::close(fd);
                continue;
            }
            fds << fd;
            grabbed << node;
        }
        if (!fds.isEmpty()) {
            m_grabs.insert(d.id, fds);
            say(QStringLiteral("hidden from the game: ") + grabbed.join(QLatin1String(", ")));
        }
        if (!denied.isEmpty())
            say(QStringLiteral("left visible (no access; not the pad's buttons or sticks when the rest is hidden): ")
                + denied.join(QLatin1String(", ")));
    }

    // A disc button: the session's disc changes in the background, one change
    // at a time; the result goes to the session log.
    void changeDisc(const QString &target, const QString &drive)
    {
        if (m_discThread) {
            say(QStringLiteral("disc %1: a disc is being changed already").arg(target));
            return;
        }
        std::optional<SessionInfo> session;
        for (const SessionInfo &s : runningSessions())
            if (s.pid == m_supervisor)
                session = s;
        if (!session) {
            say(QStringLiteral("disc %1: the session is not in the registry").arg(target));
            return;
        }
        auto result = std::make_shared<QString>();
        m_discThread = QThread::create([s = *session, target, drive, result] {
            QString done, err;
            *result = tb::changeDisc(s, drive, target, DiscChangeContext{}, &done, &err) ? done : err;
        });
        connect(m_discThread, &QThread::finished, this, [this, result, target] {
            say(QStringLiteral("disc %1: %2").arg(target, *result));
            m_discThread->deleteLater();
            m_discThread = nullptr;
        });
        m_discThread->start();
    }

    void removed(quint32 id)
    {
        for (int fd : m_grabs.take(id))
            ::close(fd);
        if (Seat *seat = m_seatOf.take(id))
            apply(seat, seat->merge.remove(id));
        say(QStringLiteral("pad gone"));
    }

    UinputSink m_sink;
    SharedSink m_shared;
    QThread *m_discThread = nullptr;
    std::vector<std::unique_ptr<Seat>> m_seats;
    QHash<quint32, Seat *> m_seatOf;
    SdlReader m_reader;
    QElapsedTimer m_clock;
    QTimer m_tick, m_parent;
    QSocketNotifier *m_signals = nullptr;
    QHash<quint32, QList<int>> m_grabs;
    QString m_file;             // who plays what (core/players.h), empty with one seat
    bool m_passthrough = false;
    bool m_paused = false;
    pid_t m_supervisor;
};

} // namespace

QStringList evdevNodesOfHidraw(const QString &hidrawPath)
{
    // /sys/class/hidraw/hidrawN/device is the HID device; its input/inputM/
    // eventK are the evdev devices the kernel driver made of it.
    const QString base = QStringLiteral("/sys/class/hidraw/%1/device/input").arg(QFileInfo(hidrawPath).fileName());
    QStringList out;
    for (const QString &input : QDir(base).entryList({QStringLiteral("input*")}, QDir::Dirs))
        for (const QString &ev : QDir(base + QLatin1Char('/') + input).entryList({QStringLiteral("event*")}, QDir::Dirs))
            out << QStringLiteral("/dev/input/") + ev;
    return out;
}

QString padHelperProblem() { return UinputSink::problem(); }

int runPadHelper(int argc, char **argv)
{
    // Before any thread: the signals are read through a signalfd.
    sigset_t set;
    sigemptyset(&set);
    for (int s : {SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGUSR2, SIGWINCH})
        sigaddset(&set, s);
    sigprocmask(SIG_BLOCK, &set, nullptr);
    const int sfd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    if (argc < 4) {
        std::fprintf(stderr, "usage: trebucket __padmap SUPERVISOR-PID MAPPING-JSON\n");
        return 2;
    }
    const pid_t supervisor = pid_t(std::atoll(argv[2]));
    if (getppid() != supervisor)
        return 0;   // the session is already gone
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(QByteArray(argv[3]), &pe);
    if (!doc.isObject()) {
        say(QStringLiteral("bad mapping: ") + pe.errorString());
        return 2;
    }
    QCoreApplication app(argc, argv);
    Helper h(doc.object(), supervisor);
    if (sfd < 0 || !h.start(sfd))
        return 1;
    return app.exec();
}

} // namespace tb::pad
