// SPDX-License-Identifier: EUPL-1.2
#include "shared/audiooutputs.h"

#include "core/settings.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <memory>
#include <utility>

namespace tb {

namespace {

constexpr int kTimeoutMs = 3000;
constexpr int kSettleMs = 300;
constexpr int kRelistenMinMs = 2000;
constexpr int kRelistenMaxMs = 60000;

const QString kSinkKey = QStringLiteral("audio/sink");
const QString kLabelKey = QStringLiteral("audio/sinkLabel");
const QString kForceKey = QStringLiteral("audio/forceSink");

// `pactl -f json list sinks`.
QList<AudioOutputs::Sink> pactlSinks(const QByteArray &json, bool *ok)
{
    QJsonParseError e;
    const QJsonDocument d = QJsonDocument::fromJson(json, &e);
    *ok = e.error == QJsonParseError::NoError && d.isArray();
    QList<AudioOutputs::Sink> out;
    for (const QJsonValue &v : d.array()) {
        const QJsonObject o = v.toObject();
        AudioOutputs::Sink s;
        s.name = o.value(QLatin1String("name")).toString();
        s.label = o.value(QLatin1String("description")).toString();
        s.id = quint32(o.value(QLatin1String("index")).toInteger());
        // Unplugged: it has ports and every one says so (an HDMI port with
        // the TV off). "availability unknown" is taken as there.
        const QJsonArray ports = o.value(QLatin1String("ports")).toArray();
        if (!ports.isEmpty()) {
            s.available = false;
            for (const QJsonValue &pv : ports)
                if (pv.toObject().value(QLatin1String("availability")).toString() != QLatin1String("not available"))
                    s.available = true;
        }
        if (!s.name.isEmpty())
            out << s;
    }
    return out;
}

// `pw-dump`: the Audio/Sink nodes and the "default" metadata's
// default.audio.sink.
QList<AudioOutputs::Sink> pwDumpSinks(const QByteArray &json, QString *current, bool *ok)
{
    QJsonParseError e;
    const QJsonDocument d = QJsonDocument::fromJson(json, &e);
    *ok = e.error == QJsonParseError::NoError && d.isArray();
    QList<AudioOutputs::Sink> out;
    for (const QJsonValue &v : d.array()) {
        const QJsonObject o = v.toObject();
        const QString type = o.value(QLatin1String("type")).toString();
        if (type == QLatin1String("PipeWire:Interface:Node")) {
            const QJsonObject props = o.value(QLatin1String("info")).toObject().value(QLatin1String("props")).toObject();
            if (props.value(QLatin1String("media.class")).toString() != QLatin1String("Audio/Sink"))
                continue;
            AudioOutputs::Sink s;
            s.id = quint32(o.value(QLatin1String("id")).toInteger());
            s.name = props.value(QLatin1String("node.name")).toString();
            s.label = props.value(QLatin1String("node.description")).toString();
            if (s.label.isEmpty())
                s.label = props.value(QLatin1String("node.nick")).toString();
            if (!s.name.isEmpty())
                out << s;
        } else if (type == QLatin1String("PipeWire:Interface:Metadata")
                   && o.value(QLatin1String("props")).toObject().value(QLatin1String("metadata.name")).toString()
                          == QLatin1String("default")) {
            for (const QJsonValue &m : o.value(QLatin1String("metadata")).toArray()) {
                const QJsonObject mo = m.toObject();
                if (mo.value(QLatin1String("key")).toString() != QLatin1String("default.audio.sink"))
                    continue;
                // The value is a JSON object, or (older PipeWire) a string of one.
                QJsonValue val = mo.value(QLatin1String("value"));
                if (val.isString())
                    val = QJsonDocument::fromJson(val.toString().toUtf8()).object();
                *current = val.toObject().value(QLatin1String("name")).toString();
            }
        }
    }
    return out;
}

} // namespace

AudioOutputs::AudioOutputs(QObject *parent) : QObject(parent)
{
    if (const QString p = QStandardPaths::findExecutable(QStringLiteral("pactl")); !p.isEmpty())
        setTool(Pactl, p);
    else if (const QString d = QStandardPaths::findExecutable(QStringLiteral("pw-dump")); !d.isEmpty())
        setTool(PwDump, d, QStandardPaths::findExecutable(QStringLiteral("wpctl")));
    m_chosen = setting(kSinkKey).toString();
    m_chosenLabel = setting(kLabelKey).toString();
    m_force = setting(kForceKey, false).toBool();
    m_settle = new QTimer(this);
    m_settle->setSingleShot(true);
    m_settle->setInterval(kSettleMs);
    connect(m_settle, &QTimer::timeout, this, &AudioOutputs::refresh);
    m_relisten = new QTimer(this);
    m_relisten->setSingleShot(true);
    connect(m_relisten, &QTimer::timeout, this, &AudioOutputs::listen);
}

AudioOutputs::~AudioOutputs()
{
    for (QProcess *p : findChildren<QProcess *>()) {
        p->disconnect(this);
        p->kill();
        p->waitForFinished(500);
    }
}

void AudioOutputs::setTool(Tool tool, const QString &program, const QString &setter)
{
    m_tool = program.isEmpty() || (tool == PwDump && setter.isEmpty()) ? None : tool;
    m_program = program;
    m_setter = setter;
}

bool AudioOutputs::idle() const { return m_running == 0 && !m_reading && !m_settle->isActive(); }

void AudioOutputs::start()
{
    if (m_tool == None)
        return;
    refresh();
    listen();
}

void AudioOutputs::run(const QString &program, const QStringList &args,
                       std::function<void(const QString &, bool)> done)
{
    auto *p = new QProcess(this);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    p->setProcessEnvironment(env);
    p->setStandardInputFile(QProcess::nullDevice());
    ++m_running;
    // finished, or errorOccurred alone when it does not start: once either way.
    auto finish = [this, p, done = std::move(done)](bool ok) {
        if (p->property("tbDone").toBool())
            return;
        p->setProperty("tbDone", true);
        --m_running;
        const QString out = ok ? QString::fromUtf8(p->readAllStandardOutput()) : QString();
        p->deleteLater();
        if (done)
            done(out, ok);
    };
    connect(p, &QProcess::finished, this,
            [finish](int code, QProcess::ExitStatus st) { finish(st == QProcess::NormalExit && code == 0); });
    connect(p, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            finish(false);
    });
    QTimer::singleShot(kTimeoutMs, p, [p] { p->kill(); });
    p->start(program, args);
}

void AudioOutputs::refresh()
{
    if (m_tool == None)
        return;
    if (m_reading) {
        m_again = true;
        return;
    }
    m_reading = true;
    read();
}

void AudioOutputs::read()
{
    if (m_tool == PwDump) {
        run(m_program, {}, [this](const QString &out, bool ok) {
            QString current;
            bool parsed = false;
            const QList<Sink> sinks = ok ? pwDumpSinks(out.toUtf8(), &current, &parsed) : QList<Sink>();
            readDone(sinks, current, ok && parsed);
        });
        return;
    }
    run(m_program, {QStringLiteral("-f"), QStringLiteral("json"), QStringLiteral("list"), QStringLiteral("sinks")},
        [this](const QString &out, bool ok) {
            bool parsed = false;
            auto sinks = std::make_shared<QList<Sink>>(ok ? pactlSinks(out.toUtf8(), &parsed) : QList<Sink>());
            if (!ok || !parsed) {
                readDone({}, {}, false);
                return;
            }
            run(m_program, {QStringLiteral("get-default-sink")}, [this, sinks](const QString &out, bool ok) {
                readDone(*sinks, out.trimmed(), ok);
            });
        });
}

void AudioOutputs::readDone(const QList<Sink> &sinks, const QString &current, bool ok)
{
    m_reading = false;
    const bool own = std::exchange(m_ownChange, false);
    if (ok) {
        bool same = sinks.size() == m_sinks.size() && current == m_current;
        for (int i = 0; same && i < sinks.size(); ++i)
            same = sinks[i].name == m_sinks[i].name && sinks[i].label == m_sinks[i].label
                && sinks[i].available == m_sinks[i].available;
        m_sinks = sinks;
        m_current = current;
        if (!same)
            Q_EMIT changed();
        // Not straight after setting it here: if the server would not take
        // it, the next change of outputs tries again, not this reading.
        if (!own)
            enforce();
    }
    if (std::exchange(m_again, false))
        refresh();
}

void AudioOutputs::enforce()
{
    if (!m_force || m_chosen.isEmpty() || m_current == m_chosen || m_reading)
        return;
    const Sink *s = find(m_chosen);
    if (!s || !s->available)
        return;   // kept for when it is back
    const Sink copy = *s;
    setDefault(copy, false);
    Q_EMIT forced(copy.label.isEmpty() ? copy.name : copy.label);
}

void AudioOutputs::setDefault(const Sink &s, bool remember)
{
    if (remember) {
        m_chosen = s.name;
        m_chosenLabel = s.label;
        setSetting(kSinkKey, s.name);
        setSetting(kLabelKey, s.label);
        Q_EMIT chosenChanged();
    }
    // Shown at once, then read back.
    if (m_current != s.name) {
        m_current = s.name;
        Q_EMIT changed();
    }
    auto after = [this](const QString &, bool) {
        m_ownChange = true;
        refresh();
    };
    if (m_tool == PwDump)
        run(m_setter, {QStringLiteral("set-default"), QString::number(s.id)}, after);
    else
        run(m_program, {QStringLiteral("set-default-sink"), s.name}, after);
}

bool AudioOutputs::choose(const QString &name)
{
    const Sink *s = find(name);
    if (!s)
        return false;
    setDefault(*s, true);
    return true;
}

void AudioOutputs::setForce(bool on)
{
    if (on == m_force)
        return;
    m_force = on;
    setSetting(kForceKey, on ? QVariant(true) : QVariant());
    // Nothing picked yet: the output in use is the one to keep.
    if (on && m_chosen.isEmpty() && !m_current.isEmpty()) {
        m_chosen = m_current;
        m_chosenLabel = currentLabel();
        setSetting(kSinkKey, m_chosen);
        setSetting(kLabelKey, m_chosenLabel);
    }
    Q_EMIT chosenChanged();
    if (on)
        refresh();
}

const AudioOutputs::Sink *AudioOutputs::find(const QString &name) const
{
    for (const Sink &s : m_sinks)
        if (s.name == name)
            return &s;
    return nullptr;
}

QVariantList AudioOutputs::sinkList() const
{
    QVariantList out;
    for (const Sink &s : m_sinks)
        out << QVariantMap{{QStringLiteral("name"), s.name},
                           {QStringLiteral("label"), s.label.isEmpty() ? s.name : s.label},
                           {QStringLiteral("available"), s.available},
                           {QStringLiteral("current"), s.name == m_current}};
    return out;
}

QString AudioOutputs::currentLabel() const
{
    const Sink *s = find(m_current);
    return s && !s->label.isEmpty() ? s->label : m_current;
}

QString AudioOutputs::chosenLabel() const
{
    if (const Sink *s = find(m_chosen); s && !s->label.isEmpty())
        return s->label;
    return m_chosenLabel.isEmpty() ? m_chosen : m_chosenLabel;
}

// `pactl subscribe`: outputs that come and go, the default changing (on
// "server") and ports plugged or unplugged (on "card"). A sink's own
// "change" is its volume or its streams, and is left alone.
void AudioOutputs::listen()
{
    if (m_tool != Pactl || m_listen)
        return;
    m_listen = new QProcess(this);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    m_listen->setProcessEnvironment(env);
    m_listen->setStandardInputFile(QProcess::nullDevice());
    m_listen->setStandardErrorFile(QProcess::nullDevice());
    connect(m_listen, &QProcess::readyReadStandardOutput, this, &AudioOutputs::onEvents);
    auto gone = [this] {
        if (!m_listen)
            return;
        m_listen->deleteLater();
        m_listen = nullptr;
        // The sound server restarted, or pactl cannot reach one: again later.
        m_relistenMs = m_relistenMs == 0 ? kRelistenMinMs : std::min(m_relistenMs * 2, kRelistenMaxMs);
        m_relisten->start(m_relistenMs);
    };
    connect(m_listen, &QProcess::finished, this, gone);
    connect(m_listen, &QProcess::errorOccurred, this, [gone](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            gone();
    });
    m_listen->start(m_program, {QStringLiteral("subscribe")});
}

void AudioOutputs::onEvents()
{
    static const QRegularExpression re(
        QStringLiteral("^Event '(new|remove)' on sink |^Event 'change' on server |^Event '(new|remove|change)' on card "));
    bool relevant = false;
    while (m_listen && m_listen->canReadLine()) {
        const QString line = QString::fromUtf8(m_listen->readLine());
        relevant = relevant || re.match(line).hasMatch();
    }
    m_relistenMs = 0;   // it reached the server
    if (relevant)
        m_settle->start();
}

} // namespace tb
