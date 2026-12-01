// SPDX-License-Identifier: EUPL-1.2
#include "shared/volume.h"

#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace tb {

namespace {

constexpr int kTimeoutMs = 3000;
// More waiting than this and new steps are dropped (a held key or button
// faster than the sound server).
constexpr int kMaxQueued = 12;

// A level read longer ago than this is not shown as the start of a step.
constexpr qint64 kFreshMs = 2000;

const QString kWpSink = QStringLiteral("@DEFAULT_AUDIO_SINK@");
const QString kPaSink = QStringLiteral("@DEFAULT_SINK@");

// pactl get-sink-volume: "Volume: front-left: 29491 /  45% / -20.81 dB, ..."
int pactlPercent(const QString &out)
{
    static const QRegularExpression re(QStringLiteral("(\\d+)%"));
    const auto m = re.match(out);
    return m.hasMatch() ? m.captured(1).toInt() : -1;
}

} // namespace

Volume::Volume(QObject *parent) : QObject(parent)
{
    if (const QString w = QStandardPaths::findExecutable(QStringLiteral("wpctl")); !w.isEmpty())
        setTool(Wpctl, w);
    else if (const QString p = QStandardPaths::findExecutable(QStringLiteral("pactl")); !p.isEmpty())
        setTool(Pactl, p);
    m_timeout = new QTimer(this);
    m_timeout->setSingleShot(true);
    m_timeout->setInterval(kTimeoutMs);
    connect(m_timeout, &QTimer::timeout, this, [this] {
        if (m_proc)
            m_proc->kill();
    });
}

Volume::~Volume()
{
    if (m_proc) {
        m_proc->disconnect(this);
        m_proc->kill();
        m_proc->waitForFinished(500);
    }
}

void Volume::setTool(Tool tool, const QString &program)
{
    m_tool = program.isEmpty() ? None : tool;
    m_program = program;
}

bool Volume::idle() const { return !m_busy && m_queue.isEmpty(); }

void Volume::setState(int level, bool muted)
{
    if (level == m_level && muted == m_muted)
        return;
    m_level = level;
    m_muted = muted;
    Q_EMIT changed();
}

void Volume::readAs(int level, bool muted)
{
    m_known = true;
    m_readAt.start();
    setState(level, muted);
}

bool Volume::step(const QString &what)
{
    if (m_tool == None)
        return false;
    const bool up = what == QLatin1String("up");
    const bool down = what == QLatin1String("down");
    const bool mute = what == QLatin1String("mute");
    if (!up && !down && !mute)
        return false;
    if (m_queue.size() >= kMaxQueued) {
        Q_EMIT shown();
        return true;
    }

    // What it will be, shown before the sound server says so; unless the
    // level was read a while ago (something else may have changed it).
    if (!m_known || m_readAt.elapsed() > kFreshMs) {
    } else if (mute) {
        setState(m_level, !m_muted);
    } else {
        const int target = up ? std::max(m_level, std::min(100, m_level + kStep)) : std::max(0, m_level - kStep);
        setState(target, false);
    }

    if (m_tool == Wpctl) {
        if (mute) {
            enqueue({QStringLiteral("set-mute"), kWpSink, QStringLiteral("toggle")});
        } else {
            // -l 1.0: no louder than 100%.
            enqueue({QStringLiteral("set-volume"), QStringLiteral("-l"), QStringLiteral("1.0"), kWpSink,
                     QStringLiteral("%1%%2").arg(kStep).arg(up ? QLatin1Char('+') : QLatin1Char('-'))});
            enqueue({QStringLiteral("set-mute"), kWpSink, QStringLiteral("0")});
        }
    } else if (mute) {
        enqueue({QStringLiteral("set-sink-mute"), kPaSink, QStringLiteral("toggle")});
    } else {
        // pactl has no upper limit: read, then set the level wanted.
        enqueue({QStringLiteral("get-sink-volume"), kPaSink}, [this, up](const QString &out, bool ok) {
            const int now = ok ? pactlPercent(out) : -1;
            if (now < 0)
                return;
            const int target = up ? std::max(now, std::min(100, now + kStep)) : std::max(0, now - kStep);
            enqueue({QStringLiteral("set-sink-mute"), kPaSink, QStringLiteral("0")}, {}, true);
            enqueue({QStringLiteral("set-sink-volume"), kPaSink, QStringLiteral("%1%").arg(target)}, {}, true);
        });
    }
    readBack();
    Q_EMIT shown();
    return true;
}

bool Volume::setLevel(int percent)
{
    if (m_tool == None)
        return false;
    percent = std::clamp(percent, 0, 100);
    setState(percent, false);
    if (m_tool == Wpctl) {
        enqueue({QStringLiteral("set-volume"), QStringLiteral("-l"), QStringLiteral("1.0"), kWpSink,
                 QStringLiteral("%1%").arg(percent)});
        enqueue({QStringLiteral("set-mute"), kWpSink, QStringLiteral("0")});
    } else {
        enqueue({QStringLiteral("set-sink-mute"), kPaSink, QStringLiteral("0")});
        enqueue({QStringLiteral("set-sink-volume"), kPaSink, QStringLiteral("%1%").arg(percent)});
    }
    readBack();
    Q_EMIT shown();
    return true;
}

bool Volume::setMuted(bool muted)
{
    if (m_tool == None)
        return false;
    setState(m_level, muted);
    const QString on = muted ? QStringLiteral("1") : QStringLiteral("0");
    if (m_tool == Wpctl)
        enqueue({QStringLiteral("set-mute"), kWpSink, on});
    else
        enqueue({QStringLiteral("set-sink-mute"), kPaSink, on});
    readBack();
    Q_EMIT shown();
    return true;
}

void Volume::refresh()
{
    if (m_tool != None)
        readBack();
}

void Volume::whenRead(std::function<void()> fn)
{
    if (m_tool == None) {
        fn();
        return;
    }
    readBack();   // after a step it is queued already
    m_waiters.append(std::move(fn));
}

// Reads the level (and mute) after whatever is queued, once.
void Volume::readBack()
{
    const QString get = m_tool == Wpctl ? QStringLiteral("get-volume") : QStringLiteral("get-sink-volume");
    if (!m_queue.isEmpty() && m_queue.last().args.value(0) == (m_tool == Wpctl ? get : QStringLiteral("get-sink-mute")))
        return;
    if (m_tool == Wpctl) {
        // "Volume: 0.45" or "Volume: 0.45 [MUTED]"
        enqueue({get, kWpSink}, [this](const QString &out, bool ok) {
            static const QRegularExpression re(QStringLiteral("Volume:\\s*([0-9.]+)"));
            const auto m = re.match(out);
            if (ok && m.hasMatch())
                readAs(int(std::lround(m.captured(1).toDouble() * 100)), out.contains(QLatin1String("[MUTED]")));
        });
        return;
    }
    auto level = std::make_shared<int>(-1);
    enqueue({get, kPaSink}, [level](const QString &out, bool ok) { *level = ok ? pactlPercent(out) : -1; });
    // "Mute: yes"
    enqueue({QStringLiteral("get-sink-mute"), kPaSink}, [this, level](const QString &out, bool ok) {
        if (ok && *level >= 0)
            readAs(*level, out.contains(QLatin1String("yes")));
    });
}

void Volume::enqueue(const QStringList &args, std::function<void(const QString &, bool)> done, bool front)
{
    if (front)
        m_queue.prepend(Job{args, std::move(done)});
    else
        m_queue.append(Job{args, std::move(done)});
    if (!m_busy)
        QTimer::singleShot(0, this, &Volume::next);
}

void Volume::next()
{
    if (m_busy || m_queue.isEmpty())
        return;
    m_running = m_queue.takeFirst();
    m_busy = true;
    if (!m_proc) {
        m_proc = new QProcess(this);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));   // "Mute: yes", not translated
        m_proc->setProcessEnvironment(env);
        m_proc->setProcessChannelMode(QProcess::SeparateChannels);
        m_proc->setStandardInputFile(QProcess::nullDevice());
        connect(m_proc, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) {
            finish(st == QProcess::NormalExit && code == 0);
        });
        connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart)
                finish(false);
        });
    }
    m_timeout->start();
    m_proc->start(m_program, m_running.args);
}

void Volume::finish(bool ok)
{
    if (!m_busy)
        return;
    m_timeout->stop();
    const QString out = ok ? QString::fromLocal8Bit(m_proc->readAllStandardOutput()) : QString();
    m_proc->readAllStandardError();
    m_busy = false;
    const Job job = std::move(m_running);
    m_running = Job();
    if (job.done)
        job.done(out, ok);
    // The next one after this slot returns (QProcess is not to be restarted
    // from its own finished()).
    if (!m_queue.isEmpty()) {
        QTimer::singleShot(0, this, &Volume::next);
        return;
    }
    // All read back: whoever waited for that.
    const auto waiters = std::exchange(m_waiters, {});
    for (const auto &fn : waiters)
        fn();
}

} // namespace tb
