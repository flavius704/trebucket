// SPDX-License-Identifier: EUPL-1.2
// /api/v1/control: what Home Assistant (or anything with the serve key or the
// Home Assistant key) asks of the front end in use here, the kiosk or the
// window, through frontcontrol.h. serve relays; the front end decides.
#include "serve/serve.h"

#include "cli/cli.h"
#include "core/game.h"
#include "core/remote.h"
#include "core/settings.h"
#include "core/supervisor.h"
#include "serve/http.h"
#include "shared/frontcontrol.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>

#include <algorithm>

namespace tb {

namespace {

constexpr int kKeptEvents = 128;
constexpr int kMaxPolls = 32;
constexpr int kMaxWaitSecs = 25;   // under the HTTP server's 30 s idle limit

// What the front end may be asked, and how long it may take to answer.
const QStringList &commands()
{
    static const QStringList c = {QStringLiteral("launch"), QStringLiteral("stop"),   QStringLiteral("pause"),
                                  QStringLiteral("key"),    QStringLiteral("volume"), QStringLiteral("output"),
                                  QStringLiteral("power"),  QStringLiteral("profile"), QStringLiteral("disc")};
    return c;
}

int statusOf(const QString &code)
{
    if (code == QLatin1String("usage"))
        return 400;
    if (code == QLatin1String("not_found"))
        return 404;
    if (code == QLatin1String("code_execution_forbidden"))
        return 403;
    if (code == QLatin1String("timeout"))
        return 504;
    if (code == QLatin1String("no_uinput") || code == QLatin1String("no_volume") || code == QLatin1String("no_outputs")
        || code == QLatin1String("unsupported"))
        return 501;
    return 409;   // no_frontend, game_running, not_running, cannot_launch...
}

QJsonObject sessionsJson()
{
    QJsonArray arr;
    for (const SessionInfo &s : runningSessions()) {
        QJsonObject o = s.toJson();
        for (const char *k : {"log", "controls", "root", "playersFile", "padHelper"})
            o.remove(QLatin1String(k));
        arr.append(o);
    }
    return {{QStringLiteral("sessions"), arr}};
}

} // namespace

void ServeDaemon::startControl()
{
    m_front = new FrontClient(this);
    connect(m_front, &FrontClient::event, this, [this](const QJsonObject &ev) { controlEvent(ev); });
    m_front->start();
}

QJsonObject ServeDaemon::controlState() const
{
    const QJsonObject front = m_front ? m_front->state() : QJsonObject();
    return {{QStringLiteral("frontend"), front.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(front)},
            {QStringLiteral("sessions"), sessionsJson().value(QLatin1String("sessions"))},
            {QStringLiteral("codeExecution"), codeExecutionAllowed()},
            {QStringLiteral("version"), QStringLiteral(TREBUCKET_VERSION)}};
}

void ServeDaemon::controlEvent(const QJsonObject &event)
{
    m_events.append({++m_seq, event});
    while (m_events.size() > kKeptEvents)
        m_events.removeFirst();
    answerPolls();
}

void ServeDaemon::answerPolls()
{
    const auto polls = std::exchange(m_polls, {});
    for (const std::shared_ptr<Poll> &p : polls) {
        QJsonArray events;
        for (const ControlEvent &e : std::as_const(m_events))
            if (e.seq > p->after)
                events.append(QJsonObject{{QStringLiteral("seq"), double(e.seq)}, {QStringLiteral("event"), e.event}});
        if (events.isEmpty()) {
            m_polls.append(p);
            continue;
        }
        delete p->timer;
        p->respond(HttpResponse::json(QJsonObject{{QStringLiteral("seq"), double(m_seq)}, {QStringLiteral("events"), events}}));
    }
}

bool ServeDaemon::handleControl(const HttpRequest &req, const Principal &who, const QString &rest,
                                const std::function<void(const HttpResponse &)> &respond)
{
    if (!rest.startsWith(QLatin1String("control/")) && rest != QLatin1String("control"))
        return false;
    const QString what = rest.mid(QStringLiteral("control/").size());
    const bool get = req.method == "GET" || req.method == "HEAD";
    const bool post = req.method == "POST";
    const auto notAllowed = [&](const char *allow) {
        HttpResponse r = HttpResponse::error(405, QStringLiteral("method_not_allowed"), QStringLiteral("method not allowed"));
        r.header("Allow", allow);
        respond(r);
        return true;
    };
    // Acting for the whole machine: the keys, or an admin.
    if (!who.admin && !who.ha) {
        respond(HttpResponse::error(403, QStringLiteral("forbidden"),
                                    QStringLiteral("control is for the serve key, the Home Assistant key or an admin profile")));
        return true;
    }

    if (what.isEmpty() || what == QLatin1String("state")) {
        if (!get)
            return notAllowed("GET, HEAD");
        QJsonObject st = controlState();
        st.insert(QStringLiteral("seq"), double(m_seq));
        respond(HttpResponse::json(st));
        return true;
    }

    // Long polling: the events after `after`, waiting up to `wait` seconds
    // for one. A client that missed some (or starts) gets "reset" and the
    // state, and goes on from "seq".
    if (what == QLatin1String("events")) {
        if (!get)
            return notAllowed("GET, HEAD");
        bool okAfter = false;
        const qint64 after = req.query.queryItemValue(QStringLiteral("after")).toLongLong(&okAfter);
        const int wait = std::clamp(req.query.queryItemValue(QStringLiteral("wait")).toInt(), 0, kMaxWaitSecs);
        const qint64 oldest = m_events.isEmpty() ? m_seq + 1 : m_events.first().seq;
        if (!okAfter || after < 0 || after > m_seq || after + 1 < oldest) {
            QJsonObject o{{QStringLiteral("seq"), double(m_seq)},
                          {QStringLiteral("events"), QJsonArray()},
                          {QStringLiteral("reset"), true},
                          {QStringLiteral("state"), controlState()}};
            respond(HttpResponse::json(o));
            return true;
        }
        auto p = std::make_shared<Poll>();
        p->after = after;
        p->respond = respond;
        if (m_polls.size() >= kMaxPolls) {
            // The oldest waiter gets what there is (nothing) and asks again.
            const std::shared_ptr<Poll> old = m_polls.takeFirst();
            delete old->timer;
            old->respond(HttpResponse::json(QJsonObject{{QStringLiteral("seq"), double(m_seq)}, {QStringLiteral("events"), QJsonArray()}}));
        }
        m_polls.append(p);
        answerPolls();
        if (m_polls.contains(p)) {
            p->timer = new QTimer(this);
            p->timer->setSingleShot(true);
            const std::weak_ptr<Poll> wp = p;
            connect(p->timer, &QTimer::timeout, this, [this, wp] {
                const std::shared_ptr<Poll> p = wp.lock();
                if (!p || !m_polls.removeOne(p))
                    return;
                p->timer->deleteLater();
                p->timer = nullptr;
                p->respond(HttpResponse::json(QJsonObject{{QStringLiteral("seq"), double(m_seq)}, {QStringLiteral("events"), QJsonArray()}}));
            });
            p->timer->start(wait * 1000);
        }
        return true;
    }

    // Play time per game for a profile (empty: the one in use here).
    if (what == QLatin1String("stats")) {
        if (!get)
            return notAllowed("GET, HEAD");
        const QString profile = req.query.queryItemValue(QStringLiteral("profile"));
        QStringList args;
        if (!profile.isEmpty()) {
            if (!Profiles::loadOrEmpty().find(profile)) {
                respond(HttpResponse::error(404, QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(profile)));
                return true;
            }
            args << QStringLiteral("--profile=") + profile;
        }
        runCli(args + QStringList{QStringLiteral("list"), QStringLiteral("--json")},
               [respond, profile](int code, const QByteArray &out, const QByteArray &err) {
                   const QJsonDocument d = QJsonDocument::fromJson(out);
                   if (code != 0 || !d.isArray()) {
                       const QJsonObject e = QJsonDocument::fromJson(err.trimmed()).object();
                       respond(HttpResponse::error(code == kCliBusy ? 503 : 500, QStringLiteral("error"),
                                                   e.value(QLatin1String("message")).toString(QString::fromUtf8(err.trimmed()))));
                       return;
                   }
                   double total = 0;
                   QJsonArray games;
                   QJsonObject last;
                   for (const QJsonValue &v : d.array()) {
                       const QJsonObject g = v.toObject();
                       const double secs = g.value(QLatin1String("playSeconds")).toDouble();
                       const QString when = g.value(QLatin1String("lastPlayed")).toString();
                       if (secs <= 0 && when.isEmpty())
                           continue;
                       total += secs;
                       const QJsonObject entry{{QStringLiteral("id"), g.value(QLatin1String("id"))},
                                               {QStringLiteral("title"), g.value(QLatin1String("title"))},
                                               {QStringLiteral("playSeconds"), secs},
                                               {QStringLiteral("lastPlayed"), when.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(when)}};
                       games.append(entry);
                       if (!when.isEmpty() && when > last.value(QLatin1String("lastPlayed")).toString())
                           last = entry;
                   }
                   QList<QJsonValue> sorted(games.begin(), games.end());
                   std::sort(sorted.begin(), sorted.end(), [](const QJsonValue &a, const QJsonValue &b) {
                       return a.toObject().value(QLatin1String("playSeconds")).toDouble()
                              > b.toObject().value(QLatin1String("playSeconds")).toDouble();
                   });
                   QJsonArray top;
                   for (const QJsonValue &v : sorted)
                       top.append(v);
                   respond(HttpResponse::json(QJsonObject{
                       {QStringLiteral("profile"), profile.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(profile)},
                       {QStringLiteral("playSeconds"), total},
                       {QStringLiteral("gamesPlayed"), int(games.size())},
                       {QStringLiteral("lastPlayed"), last.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(last)},
                       {QStringLiteral("games"), top}}));
               });
        return true;
    }

    if (!commands().contains(what)) {
        respond(HttpResponse::error(404, QStringLiteral("not_found"), QStringLiteral("no such path")));
        return true;
    }
    if (!post)
        return notAllowed("POST");
    QJsonParseError pe;
    const QJsonDocument doc = req.body.trimmed().isEmpty() ? QJsonDocument(QJsonObject()) : QJsonDocument::fromJson(req.body, &pe);
    if (!doc.isObject()) {
        respond(HttpResponse::error(400, QStringLiteral("usage"), QStringLiteral("the body is a JSON object")));
        return true;
    }
    QJsonObject body = doc.object();
    if (what == QLatin1String("launch") && !codeExecutionAllowed()) {
        respond(HttpResponse::error(403, QStringLiteral("code_execution_forbidden"), QStringLiteral("this server does not run anything")));
        return true;
    }
    // A game by its id (as the library lists it), never by a folder: the
    // front end is handed only folders of the library.
    body.remove(QStringLiteral("folder"));
    if (const QString id = body.take(QStringLiteral("game")).toString(); !id.isEmpty()) {
        QString err;
        bool broken = false;
        const std::optional<Game> g = validGameRef(id) ? findGame(id, &err, &broken) : std::nullopt;
        if (!g) {
            respond(HttpResponse::error(broken ? 500 : 404, broken ? QStringLiteral("library_error") : QStringLiteral("not_found"),
                                        err.isEmpty() ? QStringLiteral("no such game") : err));
            return true;
        }
        body.insert(QStringLiteral("folder"), g->folder);
    } else if (what == QLatin1String("launch")) {
        respond(HttpResponse::error(400, QStringLiteral("usage"), QStringLiteral("launch: which game? {\"game\": id}")));
        return true;
    }
    body.insert(QStringLiteral("cmd"), what);
    const QString by = who.ha ? QStringLiteral("Home Assistant") : who.profile.isEmpty() ? QStringLiteral("the key") : who.profile;
    m_front->request(body, [this, respond, what, by, body](const QJsonObject &answer) {
        const QString code = answer.value(QLatin1String("error")).toString();
        if (!code.isEmpty()) {
            respond(HttpResponse::error(statusOf(code), code, answer.value(QLatin1String("message")).toString()));
            return;
        }
        if (what != QLatin1String("key") && what != QLatin1String("volume"))
            log(QStringLiteral("%1 %2 for %3").arg(what, body.value(QLatin1String("folder")).toString(
                                                             body.value(QLatin1String("action")).toString(
                                                                 body.value(QLatin1String("profile")).toString())), by));
        QJsonObject o = answer;
        o.remove(QStringLiteral("ok"));
        respond(HttpResponse::json(o));
    });
    return true;
}

} // namespace tb
