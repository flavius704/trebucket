// SPDX-License-Identifier: EUPL-1.2
#include "gamenetwork.h"

#include "settings.h"

#include <QJsonArray>
#include <QJsonValue>

namespace tb {

std::optional<bool> parseNetworkSwitch(const QString &s)
{
    const QString v = s.trimmed().toLower();
    if (v == QLatin1String("on") || v == QLatin1String("true") || v == QLatin1String("yes") || v == QLatin1String("allow"))
        return true;
    if (v == QLatin1String("off") || v == QLatin1String("false") || v == QLatin1String("no") || v == QLatin1String("block"))
        return false;
    return std::nullopt;
}

GameNetwork gameNetwork(const QJsonObject &gameDoc, const QString &versionId, std::optional<bool> launch)
{
    // What the launch, the version or the game wants, and who said it.
    std::optional<bool> wish;
    QString who;
    if (launch) {
        wish = launch;
        who = *launch ? QStringLiteral("--network=on") : QStringLiteral("--network=off");
    }
    if (!wish) {
        for (const QJsonValue &x : gameDoc.value(QLatin1String("versions")).toArray()) {
            const QJsonObject v = x.toObject();
            if (v.value(QLatin1String("id")).toString() != versionId)
                continue;
            if (const QJsonValue n = v.value(QLatin1String("network")); n.isBool()) {
                wish = n.toBool();
                who = QStringLiteral("the version's \"network\": %1").arg(n.toBool() ? QLatin1String("true") : QLatin1String("false"));
            }
            break;
        }
    }
    if (!wish) {
        if (const QJsonValue n = gameDoc.value(QLatin1String("network")); n.isBool()) {
            wish = n.toBool();
            who = QStringLiteral("the game's \"network\": %1").arg(n.toBool() ? QLatin1String("true") : QLatin1String("false"));
        }
    }

    const bool global = gamesNetworkBlocked();
    const bool mayLift = gamesMayLiftNetworkBlock();
    GameNetwork r;
    if (wish && !*wish) {
        r.blocked = true;
        r.why = who;
        r.howToAllow = launch ? QStringLiteral("launch it without --network=off")
                              : QStringLiteral("launch it with --network=on, or take \"network\": false out of trebucket.json");
        if (global && !mayLift)
            r.howToAllow = QStringLiteral("trebucket config game-network allow, then ") + r.howToAllow;
        return r;
    }
    if (wish && *wish) {
        if (!global) {
            r.why = who;
        } else if (mayLift) {
            r.why = who + QStringLiteral(" (network/allowGameOverride lifts network/blockGames)");
        } else {
            r.blocked = true;
            r.why = QStringLiteral("network/blockGames; %1 does not lift it without network/allowGameOverride").arg(who);
            r.howToAllow = QStringLiteral("trebucket config game-network allow, or trebucket config game-network-override on");
        }
        return r;
    }
    r.blocked = global;
    r.why = QStringLiteral("network/blockGames");
    if (global)
        r.howToAllow = QStringLiteral("trebucket config game-network allow");
    return r;
}

} // namespace tb
