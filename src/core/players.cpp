// SPDX-License-Identifier: EUPL-1.2
#include "players.h"

#include "profiles.h"
#include "supervisor.h"
#include "util.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>

#include <csignal>

namespace tb {

Multiplayer multiplayerOf(const QJsonObject &gameDoc, const QString &versionId)
{
    QJsonValue mode = gameDoc.value(QLatin1String("isMultiplayer"));
    QJsonValue max = gameDoc.value(QLatin1String("maxPlayers"));
    for (const QJsonValue &x : gameDoc.value(QLatin1String("versions")).toArray()) {
        const QJsonObject v = x.toObject();
        if (v.value(QLatin1String("id")).toString() != versionId)
            continue;
        if (v.contains(QLatin1String("isMultiplayer")))
            mode = v.value(QLatin1String("isMultiplayer"));
        if (v.contains(QLatin1String("maxPlayers")))
            max = v.value(QLatin1String("maxPlayers"));
    }
    Multiplayer m;
    if (mode.toString() == QLatin1String("split"))
        m.mode = PlayMode::Split;
    else if (mode.toString() == QLatin1String("hotSeat"))
        m.mode = PlayMode::HotSeat;
    m.maxPlayers = qMax(1, max.toInt(1));
    return m;
}

std::optional<QList<Player>> playersFor(const Multiplayer &m, const QStringList &refs, QString *err)
{
    const auto no = [err](const QString &why) {
        if (err)
            *err = why;
        return std::nullopt;
    };
    if (!m.split())
        return no(QStringLiteral("this game has no split multiplayer"));
    if (refs.size() > m.maxPlayers)
        return no(QStringLiteral("this game takes %1 players at most").arg(m.maxPlayers));
    const Profiles ps = Profiles::loadOrEmpty();
    QList<Player> out;
    for (const QString &ref : refs) {
        const Profile *p = ps.find(ref);
        if (!p)
            return no(QStringLiteral("no profile '%1'").arg(ref));
        for (const Player &o : std::as_const(out))
            if (o.profile == p->id)
                return no(QStringLiteral("%1 is listed twice").arg(p->displayName()));
        out.append(Player{p->id, p->displayName(), p->pads});
    }
    return out;
}

QString playersFilePath(qint64 supervisorPid)
{
    return sessionsDir() + QStringLiteral("/%1.players").arg(supervisorPid);
}

bool writePlayers(const QString &file, const QList<Player> &players, QString *err)
{
    QJsonArray a;
    for (const Player &p : players)
        a.append(QJsonObject{{QStringLiteral("profile"), p.profile},
                             {QStringLiteral("name"), p.name},
                             {QStringLiteral("pads"), QJsonArray::fromStringList(p.pads)}});
    return atomicWrite(file, QJsonDocument(QJsonObject{{QStringLiteral("players"), a}}).toJson(QJsonDocument::Compact), err);
}

QList<Player> readPlayers(const QString &file)
{
    QFile f(file);
    if (file.isEmpty() || !f.open(QIODevice::ReadOnly))
        return {};
    QList<Player> out;
    const QJsonObject doc = QJsonDocument::fromJson(f.readAll()).object();
    for (const QJsonValue &x : doc.value(QLatin1String("players")).toArray()) {
        const QJsonObject o = x.toObject();
        Player p;
        p.profile = o.value(QLatin1String("profile")).toString();
        p.name = o.value(QLatin1String("name")).toString();
        for (const QJsonValue &k : o.value(QLatin1String("pads")).toArray())
            p.pads << k.toString();
        out << p;
    }
    return out;
}

QString usePadFor(const QString &key, const QString &profile)
{
    const ProfileOp r = assignPad(key, profile);
    if (!r.ok)
        return r.error;
    for (const SessionInfo &s : runningSessions()) {
        QList<Player> players = readPlayers(s.playersFile);
        if (players.isEmpty())
            continue;
        for (Player &p : players) {
            p.pads.removeAll(key);
            if (p.profile == r.profile.id)
                p.pads << key;
        }
        QString err;
        if (!writePlayers(s.playersFile, players, &err))
            return err;
        if (isPadHelper(s.padHelper))
            ::kill(pid_t(s.padHelper), SIGWINCH);
    }
    return {};
}

bool isPadHelper(qint64 pid)
{
    if (pid <= 0)
        return false;
    QFile f(QStringLiteral("/proc/%1/cmdline").arg(pid));
    return f.open(QIODevice::ReadOnly) && f.readAll().split('\0').contains("__padmap");
}

} // namespace tb
