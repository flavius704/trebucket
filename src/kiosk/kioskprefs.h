// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <functional>

namespace tb {

// What the kiosk remembers for someone: favourite games and how the page
// looks. Kept per profile in the config dir, so it follows the person to
// every machine sharing it (and is synced with the local copy):
//   kiosk.json            without profiles
//   kiosk.<profile>.json  with them
//   {"schema": 1, "favorites": ["some-game", …], "columns": 6, "sort": "title",
//    "titles": true, "hideUnplayable": false, "clock": "locale"}
// Unknown keys are kept as written.
struct KioskPrefs {
    static constexpr int kMinColumns = 3;
    static constexpr int kMaxColumns = 9;

    QStringList favorites;    // game ids, in the order they were added
    int columns = 6;          // covers per row
    QString sort = QStringLiteral("title");   // title, recent, year, playtime
    bool titles = true;       // titles under the covers
    bool hideUnplayable = false;   // games none of whose versions can run here
    QString clock = QStringLiteral("locale");  // locale, 24h, 12h, off
    QJsonObject extra;

    static QStringList sorts() { return {QStringLiteral("title"), QStringLiteral("recent"), QStringLiteral("year"), QStringLiteral("playtime")}; }
    static QStringList clocks() { return {QStringLiteral("locale"), QStringLiteral("24h"), QStringLiteral("12h"), QStringLiteral("off")}; }

    static QString path(const QString &profile);
    // Missing or unreadable: the defaults.
    static KioskPrefs load(const QString &profile);
    // Read-modify-write under the file's lock.
    static bool modify(const QString &profile, const std::function<void(KioskPrefs &)> &fn, QString *err = nullptr);

    QJsonObject toJson() const;
    static KioskPrefs fromJson(const QJsonObject &o);
    // For QML: the settings (not the favourites).
    QVariantMap toMap() const;
    // One setting from QML; false if the key or value is not one.
    bool set(const QString &key, const QVariant &value);
};

} // namespace tb
