// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QList>
#include <QObject>
#include <QString>
#include <QVariantList>

#include <functional>

class QProcess;
class QTimer;

namespace tb {

// The sound outputs (sinks), as `kiosk.audio`: which there are, which one is
// the default, and picking another. Through pactl (PulseAudio, or PipeWire's
// pipewire-pulse), else pw-dump and wpctl (PipeWire with WirePlumber).
//
// The output picked is this machine's (audio/sink in localSettingsFile(),
// core/settings.h): sink names belong to the hardware, not to a config folder
// several machines share. With audio/forceSink it is made the default again
// whenever something else became the default, on the kiosk's start, before
// each launch and (with pactl, which reports it) as soon as outputs come and
// go. While it is missing or unplugged (an HDMI TV switched off) whatever the
// sound server chose stays, and the choice is kept for when it is back.
class AudioOutputs : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool available READ available CONSTANT)
    // {name, label, available, current} each, in the sound server's order.
    Q_PROPERTY(QVariantList sinks READ sinkList NOTIFY changed)
    Q_PROPERTY(QString current READ current NOTIFY changed)          // the default's name
    Q_PROPERTY(QString currentLabel READ currentLabel NOTIFY changed)
    Q_PROPERTY(QString chosen READ chosen NOTIFY chosenChanged)        // audio/sink
    Q_PROPERTY(QString chosenLabel READ chosenLabel NOTIFY chosenChanged)
    Q_PROPERTY(bool force READ force WRITE setForce NOTIFY chosenChanged)
public:
    enum Tool { None, Pactl, PwDump };
    struct Sink {
        QString name;           // node.name: what stays the same between boots
        QString label;          // its description
        bool available = true;  // false: every port of it is unplugged
        quint32 id = 0;         // PipeWire's object id (wpctl set-default)
    };

    explicit AudioOutputs(QObject *parent = nullptr);
    ~AudioOutputs() override;

    // Which programs speak to the sound server (tests: scripts standing in
    // for them); `setter` is wpctl for PwDump. Before start().
    void setTool(Tool tool, const QString &program, const QString &setter = QString());
    Tool tool() const { return m_tool; }
    bool available() const { return m_tool != None; }

    // Reads the outputs and, with pactl, keeps listening for changes.
    void start();
    // Reads the outputs again (then makes the chosen one the default, when
    // forced). Calls while a reading runs make one more after it.
    Q_INVOKABLE void refresh();
    // Makes `name` the default and remembers it as the chosen output.
    // False when there is no such output.
    Q_INVOKABLE bool choose(const QString &name);

    QList<Sink> sinks() const { return m_sinks; }
    QVariantList sinkList() const;
    QString current() const { return m_current; }
    QString currentLabel() const;
    QString chosen() const { return m_chosen; }
    QString chosenLabel() const;
    bool force() const { return m_force; }
    void setForce(bool on);
    // Nothing runs or waits (tests).
    bool idle() const;

Q_SIGNALS:
    void changed();
    void chosenChanged();
    // The chosen output was made the default again (forceSink).
    void forced(const QString &label);

private:
    void run(const QString &program, const QStringList &args, std::function<void(const QString &, bool)> done);
    void read();
    void readDone(const QList<Sink> &sinks, const QString &current, bool ok);
    void enforce();
    void setDefault(const Sink &s, bool remember);
    void listen();
    void onEvents();
    const Sink *find(const QString &name) const;

    Tool m_tool = None;
    QString m_program, m_setter;
    QList<Sink> m_sinks;
    QString m_current;
    int m_running = 0;          // commands under way
    bool m_reading = false, m_again = false;
    bool m_ownChange = false;   // the next reading follows a default set here
    QString m_chosen, m_chosenLabel;   // audio/sink, audio/sinkLabel
    bool m_force = false;              // audio/forceSink
    QProcess *m_listen = nullptr;
    QTimer *m_settle = nullptr;    // events come in bursts: one reading after them
    QTimer *m_relisten = nullptr;
    int m_relistenMs = 0;
};

} // namespace tb
