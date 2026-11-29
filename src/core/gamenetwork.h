// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QString>
#include <optional>

namespace tb {

// Whether a launch reaches the network (SpawnSpec::noNetwork). What counts,
// the first that says something:
//
//   `launch --network=on|off`     for this one launch
//   the version's "network"       true or false
//   the game's "network"
//   network/blockGames            the setting (core/settings.h)
//
// false (off) always applies, whatever the setting. true (on) lifts the
// block of network/blockGames only with network/allowGameOverride on;
// without the block it changes nothing. Saying nothing follows the setting.
struct GameNetwork {
    bool blocked = false;
    // Why, for the log: "network/blockGames", "the version's \"network\": false"…
    QString why;
    // With blocked: what would start it with the network, for an error
    // message ("trebucket config game-network allow", …).
    QString howToAllow;
};

// `launch`: --network, nullopt when not given.
GameNetwork gameNetwork(const QJsonObject &gameDoc, const QString &versionId, std::optional<bool> launch = {});

// "on"/"off" (also true/false, yes/no, allow/block); nullopt for anything else.
std::optional<bool> parseNetworkSwitch(const QString &s);

} // namespace tb
