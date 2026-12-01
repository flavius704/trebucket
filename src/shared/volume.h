// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>

class QProcess;
class QTimer;

namespace tb {

// The volume of the default audio output, as `kiosk.volume`: through
// wpctl (PipeWire with WirePlumber), else pactl (PulseAudio, or PipeWire's
// pipewire-pulse), whichever is found first on PATH. The commands run one
// at a time, in the order asked; the level shown changes at once and is
// then read back from the sound server.
class Volume : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool available READ available CONSTANT)
    // 0..100, or over 100 when something else set it louder.
    Q_PROPERTY(int level READ level NOTIFY changed)
    Q_PROPERTY(bool muted READ muted NOTIFY changed)
public:
    static constexpr int kStep = 5;
    enum Tool { None, Wpctl, Pactl };

    explicit Volume(QObject *parent = nullptr);
    ~Volume() override;

    // Which program speaks to the sound server (tests: a script standing in
    // for it). Before the first command.
    void setTool(Tool tool, const QString &program);
    Tool tool() const { return m_tool; }

    bool available() const { return m_tool != None; }
    int level() const { return m_level; }
    bool muted() const { return m_muted; }

    // A step louder or quieter (either also unmutes), mute on/off; then
    // shown(). False when there is nothing to do it with.
    Q_INVOKABLE bool up() { return step(QStringLiteral("up")); }
    Q_INVOKABLE bool down() { return step(QStringLiteral("down")); }
    Q_INVOKABLE bool toggleMute() { return step(QStringLiteral("mute")); }
    // "up", "down" or "mute".
    Q_INVOKABLE bool step(const QString &what);
    // To a level (clamped to 0..100), unmuted; and mute on or off. False
    // without a sound server tool.
    bool setLevel(int percent);
    bool setMuted(bool muted);
    // Reads the level again.
    Q_INVOKABLE void refresh();
    // fn once the level has been read again after everything asked so far
    // (or the reading failed); at once when there is nothing to read with.
    void whenRead(std::function<void()> fn);
    // No command waits or runs (tests).
    bool idle() const;

Q_SIGNALS:
    void changed();
    // A key, the pad or the command line changed it: show the bar.
    void shown();

private:
    struct Job {
        QStringList args;
        // The command's standard output; ok: it exited 0.
        std::function<void(const QString &out, bool ok)> done;
    };
    void enqueue(const QStringList &args, std::function<void(const QString &, bool)> done = {}, bool front = false);
    void readBack();
    void next();
    void finish(bool ok);
    void setState(int level, bool muted);
    // What the sound server said.
    void readAs(int level, bool muted);

    Tool m_tool = None;
    QString m_program;
    int m_level = 0;
    bool m_muted = false;
    bool m_known = false;      // read at least once
    QElapsedTimer m_readAt;
    QList<Job> m_queue;
    QProcess *m_proc = nullptr;
    QTimer *m_timeout = nullptr;
    Job m_running;
    bool m_busy = false;
    QList<std::function<void()>> m_waiters;
};

} // namespace tb
