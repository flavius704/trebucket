// SPDX-License-Identifier: EUPL-1.2
#include "shared/frontbridge.h"

#include "core/profiles.h"
#include "core/settings.h"
#include "core/supervisor.h"
#include "shared/audiooutputs.h"
#include "shared/frontcontrol.h"
#include "shared/gamekeys.h"
#include "shared/power.h"
#include "shared/sessionmanager.h"
#include "shared/volume.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QPointer>
#include <QTimer>

#include <utility>

namespace tb {

namespace {

QJsonObject fail(const QString &code, const QString &message)
{
    return {{QStringLiteral("error"), code}, {QStringLiteral("message"), message}};
}

QJsonObject ok(QJsonObject extra = {})
{
    extra.insert(QStringLiteral("ok"), true);
    return extra;
}

struct Button {
    const char *name;
    int qtKey;          // in the front end
    const char *game;   // typed into a game
};

// The kiosk's keys are what the gamepad sends it (kiosk/padinput.cpp).
const Button kButtons[] = {
    {"up", Qt::Key_Up, "up"},
    {"down", Qt::Key_Down, "down"},
    {"left", Qt::Key_Left, "left"},
    {"right", Qt::Key_Right, "right"},
    {"enter", Qt::Key_Return, "enter"},
    {"back", Qt::Key_Escape, "esc"},
    {"menu", Qt::Key_Menu, "enter"},
    {"view", Qt::Key_Search, "tab"},
    {"prev", Qt::Key_Back, "pageup"},
    {"next", Qt::Key_Forward, "pagedown"},
    {"x", Qt::Key_S, "x"},
    {"y", Qt::Key_F, "y"},
    {"home", 0, nullptr},
};

const Button *button(const QString &name)
{
    for (const Button &b : kButtons)
        if (name == QLatin1String(b.name))
            return &b;
    return nullptr;
}

} // namespace

QStringList FrontBridge::keyNames()
{
    QStringList out;
    for (const Button &b : kButtons)
        out << QString::fromLatin1(b.name);
    return out;
}

int FrontBridge::uiKeyFor(const QString &name)
{
    const Button *b = button(name);
    return b ? b->qtKey : 0;
}

QString FrontBridge::gameKeyFor(const QString &name)
{
    const Button *b = button(name);
    return b && b->game ? QString::fromLatin1(b->game) : name;
}

FrontBridge::FrontBridge(Parts parts, QObject *parent) : QObject(parent), m_parts(std::move(parts))
{
    m_control = new FrontControl(m_parts.kind, this);
    m_control->setStateSource([this] { return state(); });
    setUp();
    m_gamepads = readGamepads();
    auto *pads = new QTimer(this);
    pads->setInterval(60 * 1000);
    connect(pads, &QTimer::timeout, this, [this] {
        QJsonArray now = readGamepads();
        if (now != m_gamepads) {
            m_gamepads = std::move(now);
            changed();
        }
    });
    pads->start();
}

FrontBridge::~FrontBridge() = default;

QJsonArray FrontBridge::readGamepads(const QString &root)
{
    const auto read = [](const QString &path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
    };
    // A level the driver gives only in words (capacity_level).
    static const QHash<QString, int> levels = {{QStringLiteral("Full"), 100},   {QStringLiteral("High"), 75},
                                               {QStringLiteral("Normal"), 50},  {QStringLiteral("Low"), 20},
                                               {QStringLiteral("Critical"), 5}};
    QJsonArray out;
    const QDir dir(root);
    for (const QString &name : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const QString base = dir.filePath(name) + QLatin1Char('/');
        if (read(base + QStringLiteral("scope")) != QLatin1String("Device"))
            continue;
        bool ok = false;
        int level = read(base + QStringLiteral("capacity")).toInt(&ok);
        if (!ok)
            level = levels.value(read(base + QStringLiteral("capacity_level")), -1);
        QString model = read(base + QStringLiteral("model_name"));
        out.append(QJsonObject{{QStringLiteral("name"), model.isEmpty() ? name : model},
                               {QStringLiteral("id"), name},
                               {QStringLiteral("level"), level},
                               {QStringLiteral("status"), read(base + QStringLiteral("status"))}});
    }
    return out;
}

bool FrontBridge::listen(QString *err)
{
    if (!m_control->listen(err))
        return false;
    // Made now, so the display server knows it by the time it is typed on.
    if (!m_keyboard.isOpen())
        m_keyboard.open(&m_keyboardError);
    return true;
}

void FrontBridge::changed() { m_control->stateChanged(); }

QJsonObject FrontBridge::volumeJson() const
{
    if (!m_parts.volume || !m_parts.volume->available())
        return {{QStringLiteral("available"), false}};
    return {{QStringLiteral("available"), true},
            {QStringLiteral("level"), m_parts.volume->level()},
            {QStringLiteral("muted"), m_parts.volume->muted()}};
}

QJsonObject FrontBridge::state() const
{
    QJsonObject st;
    const Profiles all = Profiles::loadOrEmpty();
    const QString me = m_parts.profile ? m_parts.profile() : QString();
    QJsonArray profiles;
    for (const Profile &p : all.list) {
        profiles.append(QJsonObject{{QStringLiteral("id"), p.id}, {QStringLiteral("name"), p.displayName()}});
        if (p.id == me)
            st.insert(QStringLiteral("profileName"), p.displayName());
    }
    st.insert(QStringLiteral("profiles"), profiles);
    st.insert(QStringLiteral("profile"), me.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(me));
    st.insert(QStringLiteral("codeExecution"), codeExecutionAllowed());
    st.insert(QStringLiteral("volume"), volumeJson());
    if (m_parts.audio && m_parts.audio->available()) {
        QJsonArray outs;
        for (const AudioOutputs::Sink &s : m_parts.audio->sinks())
            outs.append(QJsonObject{{QStringLiteral("name"), s.name},
                                    {QStringLiteral("label"), s.label},
                                    {QStringLiteral("available"), s.available}});
        st.insert(QStringLiteral("outputs"), QJsonObject{{QStringLiteral("list"), outs},
                                                         {QStringLiteral("current"), m_parts.audio->current()}});
    }
    if (m_parts.power) {
        QJsonObject pw;
        const QVariantMap a = m_parts.power->actions();
        for (auto it = a.begin(); it != a.end(); ++it)
            pw.insert(it.key(), it.value().toBool());
        st.insert(QStringLiteral("power"), pw);
    }
    QJsonArray sessions;
    for (const SessionInfo &s : m_parts.sessions->sessions()) {
        QJsonObject o = s.toJson();
        // Only what a client of the front end needs.
        for (const char *k : {"log", "controls", "root", "playersFile", "padHelper"})
            o.remove(QLatin1String(k));
        const StateControls c = GameKeys::controlsOf(s);
        o.insert(QStringLiteral("canPause"), c.pauses());
        o.insert(QStringLiteral("paused"), m_parts.gameKeys && m_parts.gameKeys->isPaused(s.pid));
        sessions.append(o);
    }
    st.insert(QStringLiteral("sessions"), sessions);
    const QJsonObject starting = m_parts.starting ? m_parts.starting() : QJsonObject();
    st.insert(QStringLiteral("starting"), starting.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(starting));
    st.insert(QStringLiteral("inFront"), m_parts.uiInFront && !m_parts.uiInFront() && !m_parts.sessions->sessions().isEmpty()
                                             ? QStringLiteral("game")
                                             : QStringLiteral("frontend"));
    st.insert(QStringLiteral("keys"), QJsonArray::fromStringList(keyNames()));
    st.insert(QStringLiteral("gamepads"), m_gamepads);
    return st;
}

void FrontBridge::setUp()
{
    SessionManager *sm = m_parts.sessions;
    connect(sm, &SessionManager::sessionsChanged, this, &FrontBridge::changed);
    connect(sm, &SessionManager::sessionEvent, this, [this](const QString &, const QJsonObject &ev) {
        // "status" and "progress" while starting: the front end's starting()
        // has them.
        if (ev.value(QLatin1String("event")).toString() != QLatin1String("log"))
            changed();
    });
    connect(sm, &SessionManager::sessionEnded, this, [this](const QString &folder, const QJsonObject &report) {
        m_control->publish({{QStringLiteral("event"), QStringLiteral("ended")},
                            {QStringLiteral("folder"), folder},
                            {QStringLiteral("report"), report}});
        changed();
    });
    connect(sm, &SessionManager::discChanged, this, [this](const QString &folder, bool good, const QString &msg) {
        m_control->publish({{QStringLiteral("event"), QStringLiteral("disc")},
                            {QStringLiteral("folder"), folder},
                            {QStringLiteral("ok"), good},
                            {QStringLiteral("message"), msg}});
    });
    if (m_parts.volume)
        connect(m_parts.volume, &Volume::changed, this, &FrontBridge::changed);
    if (m_parts.audio)
        connect(m_parts.audio, &AudioOutputs::changed, this, &FrontBridge::changed);
    if (m_parts.power)
        connect(m_parts.power, &Power::changed, this, &FrontBridge::changed);

    // The session a request is about: its folder, else the last one.
    const auto sessionOf = [sm](const QJsonObject &req) -> std::optional<SessionInfo> {
        const QString folder = req.value(QLatin1String("folder")).toString();
        if (!folder.isEmpty())
            return sm->sessionFor(folder);
        const QList<SessionInfo> all = sm->sessions();
        if (all.isEmpty())
            return std::nullopt;
        return all.last();
    };

    m_control->on(QStringLiteral("launch"), [this](const QJsonObject &req, const FrontControl::Reply &reply) {
        if (!codeExecutionAllowed())
            return reply(fail(QStringLiteral("code_execution_forbidden"), QStringLiteral("this machine does not run anything")));
        const QString folder = req.value(QLatin1String("folder")).toString();
        if (folder.isEmpty())
            return reply(fail(QStringLiteral("usage"), QStringLiteral("launch: no folder")));
        const QString profile = req.value(QLatin1String("profile")).toString();
        if (!profile.isEmpty() && !Profiles::loadOrEmpty().find(profile))
            return reply(fail(QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(profile)));
        const QString why = m_parts.launch(folder, req.value(QLatin1String("version")).toString(), profile,
                                           req.value(QLatin1String("update")).toBool());
        if (!why.isEmpty())
            return reply(fail(QStringLiteral("cannot_launch"), why));
        reply(ok({{QStringLiteral("folder"), folder}}));
    });

    m_control->on(QStringLiteral("stop"), [this, sessionOf](const QJsonObject &req, const FrontControl::Reply &reply) {
        const auto s = sessionOf(req);
        if (!s)
            return reply(fail(QStringLiteral("not_running"), QStringLiteral("no game is running")));
        const QString why = m_parts.stop(s->gameFolder);
        if (!why.isEmpty())
            return reply(fail(QStringLiteral("stop_failed"), why));
        reply(ok({{QStringLiteral("folder"), s->gameFolder}}));
    });

    m_control->on(QStringLiteral("pause"), [this, sessionOf](const QJsonObject &req, const FrontControl::Reply &reply) {
        const auto s = sessionOf(req);
        if (!s)
            return reply(fail(QStringLiteral("not_running"), QStringLiteral("no game is running")));
        if (!m_parts.gameKeys || !GameKeys::controlsOf(*s).pauses())
            return reply(fail(QStringLiteral("no_pause"), QStringLiteral("this game has no pause keys (pauseKeys)")));
        if (m_parts.uiInFront && m_parts.uiInFront())
            return reply(fail(QStringLiteral("not_in_front"),
                              QStringLiteral("the %1 is in front of the game, which is paused while it is").arg(m_parts.kind)));
        const bool now = m_parts.gameKeys->isPaused(s->pid);
        const QJsonValue want = req.value(QLatin1String("paused"));
        const bool paused = want.isBool() ? want.toBool() : !now;
        if (paused && !now)
            m_parts.gameKeys->pause(*s);
        else if (!paused && now)
            m_parts.gameKeys->resume(*s);
        reply(ok({{QStringLiteral("folder"), s->gameFolder}, {QStringLiteral("paused"), paused}}));
    });

    m_control->on(QStringLiteral("key"), [this](const QJsonObject &req, const FrontControl::Reply &reply) {
        const QString name = req.value(QLatin1String("key")).toString().trimmed().toLower();
        if (name.isEmpty())
            return reply(fail(QStringLiteral("usage"), QStringLiteral("key: which one?")));
        if (name == QLatin1String("home")) {
            if (!m_parts.home)
                return reply(fail(QStringLiteral("unsupported"), QStringLiteral("the %1 has no home button").arg(m_parts.kind)));
            m_parts.home();
            return reply(ok({{QStringLiteral("to"), QStringLiteral("frontend")}}));
        }
        const bool toUi = m_parts.uiInFront && m_parts.uiInFront() && m_parts.uiKey;
        if (toUi) {
            const int k = uiKeyFor(name);
            if (!k)
                return reply(fail(QStringLiteral("usage"), QStringLiteral("unknown button '%1' (%2)")
                                                               .arg(name, keyNames().join(QLatin1String(", ")))));
            m_parts.uiKey(k);
            return reply(ok({{QStringLiteral("to"), QStringLiteral("frontend")}}));
        }
        QString err;
        const QList<QList<int>> combos = parseQuitKeys({gameKeyFor(name)}, &err);
        if (combos.isEmpty())
            return reply(fail(QStringLiteral("usage"), err.isEmpty() ? QStringLiteral("unknown key '%1'").arg(name) : err));
        if (!m_keyboard.isOpen() && !m_keyboard.open(&m_keyboardError))
            return reply(fail(QStringLiteral("no_uinput"), m_keyboardError));
        m_keyboard.type(combos);
        reply(ok({{QStringLiteral("to"), QStringLiteral("focus")}}));
    });

    m_control->on(QStringLiteral("volume"), [this](const QJsonObject &req, const FrontControl::Reply &reply) {
        Volume *v = m_parts.volume;
        if (!v || !v->available())
            return reply(fail(QStringLiteral("no_volume"), QStringLiteral("neither wpctl nor pactl is installed")));
        const QString step = req.value(QLatin1String("step")).toString();
        const QJsonValue level = req.value(QLatin1String("level"));
        const QJsonValue muted = req.value(QLatin1String("muted"));
        if (!step.isEmpty() && !v->step(step))
            return reply(fail(QStringLiteral("usage"), QStringLiteral("unknown volume step '%1' (up, down, mute)").arg(step)));
        if (level.isDouble())
            v->setLevel(level.toInt());
        if (muted.isBool())
            v->setMuted(muted.toBool());
        const QPointer<FrontBridge> self(this);
        v->whenRead([self, reply] {
            if (self)
                reply(ok({{QStringLiteral("volume"), self->volumeJson()}}));
        });
    });

    m_control->on(QStringLiteral("output"), [this](const QJsonObject &req, const FrontControl::Reply &reply) {
        if (!m_parts.audio || !m_parts.audio->available())
            return reply(fail(QStringLiteral("no_outputs"), QStringLiteral("the sound outputs cannot be read here")));
        const QString name = req.value(QLatin1String("name")).toString();
        if (!m_parts.audio->choose(name))
            return reply(fail(QStringLiteral("not_found"), QStringLiteral("no sound output '%1'").arg(name)));
        reply(ok({{QStringLiteral("output"), name}}));
    });

    m_control->on(QStringLiteral("power"), [this](const QJsonObject &req, const FrontControl::Reply &reply) {
        const QString action = req.value(QLatin1String("action")).toString();
        if (!m_parts.power || !Power::isAction(action))
            return reply(fail(QStringLiteral("usage"), QStringLiteral("power: suspend, reboot or poweroff")));
        const QJsonObject starting = m_parts.starting ? m_parts.starting() : QJsonObject();
        if (!m_parts.sessions->sessions().isEmpty() || !starting.isEmpty())
            return reply(fail(QStringLiteral("game_running"), QStringLiteral("a game is running: stop it first")));
        // The answer goes before the machine does.
        reply(ok({{QStringLiteral("action"), action}}));
        const QPointer<Power> power(m_parts.power);
        QTimer::singleShot(300, this, [power, action] {
            if (power)
                power->run(action, [action](const QString &e) {
                    if (!e.isEmpty())
                        qWarning("trebucket: %s refused: %s", qPrintable(action), qPrintable(e));
                });
        });
    });

    m_control->on(QStringLiteral("profile"), [this](const QJsonObject &req, const FrontControl::Reply &reply) {
        const QString id = req.value(QLatin1String("profile")).toString();
        const Profiles all = Profiles::loadOrEmpty();
        const Profile *p = all.find(id);
        if (!p)
            return reply(fail(QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(id)));
        const QString why = m_parts.pickProfile ? m_parts.pickProfile(p->id) : QStringLiteral("not here");
        if (!why.isEmpty())
            return reply(fail(QStringLiteral("cannot_pick"), why));
        reply(ok({{QStringLiteral("profile"), p->id}}));
    });

    m_control->on(QStringLiteral("disc"), [this, sessionOf](const QJsonObject &req, const FrontControl::Reply &reply) {
        const auto s = sessionOf(req);
        if (!s)
            return reply(fail(QStringLiteral("not_running"), QStringLiteral("no game is running")));
        const QString target = req.value(QLatin1String("target")).toString();
        if (target.isEmpty())
            return reply(fail(QStringLiteral("usage"), QStringLiteral("disc: next, previous, eject or a number")));
        QString err;
        if (!m_parts.sessions->changeDisc(s->gameFolder, req.value(QLatin1String("drive")).toString(), target, &err))
            return reply(fail(QStringLiteral("cannot_change"), err));
        reply(ok({{QStringLiteral("folder"), s->gameFolder}}));
    });
}

} // namespace tb
