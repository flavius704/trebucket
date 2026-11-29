// SPDX-License-Identifier: EUPL-1.2
#include "kioskprefs.h"

#include "core/lock.h"
#include "core/util.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>

namespace tb {

QString KioskPrefs::path(const QString &profile)
{
    return configDir() + (profile.isEmpty() ? QStringLiteral("/kiosk.json") : QStringLiteral("/kiosk.%1.json").arg(profile));
}

QJsonObject KioskPrefs::toJson() const
{
    QJsonObject o = extra;
    o.insert(QStringLiteral("schema"), 1);
    o.insert(QStringLiteral("favorites"), QJsonArray::fromStringList(favorites));
    o.insert(QStringLiteral("columns"), columns);
    o.insert(QStringLiteral("sort"), sort);
    o.insert(QStringLiteral("titles"), titles);
    o.insert(QStringLiteral("hideUnplayable"), hideUnplayable);
    o.insert(QStringLiteral("clock"), clock);
    return o;
}

KioskPrefs KioskPrefs::fromJson(const QJsonObject &o)
{
    KioskPrefs p;
    p.extra = o;
    for (const char *k : {"schema", "favorites", "columns", "sort", "titles", "hideUnplayable", "clock"})
        p.extra.remove(QLatin1String(k));
    for (const QJsonValue &v : o.value(QLatin1String("favorites")).toArray())
        if (const QString id = v.toString(); !id.isEmpty() && !p.favorites.contains(id))
            p.favorites << id;
    if (o.value(QLatin1String("columns")).isDouble())
        p.columns = std::clamp(o.value(QLatin1String("columns")).toInt(), kMinColumns, kMaxColumns);
    if (const QString s = o.value(QLatin1String("sort")).toString(); sorts().contains(s))
        p.sort = s;
    if (o.value(QLatin1String("titles")).isBool())
        p.titles = o.value(QLatin1String("titles")).toBool();
    if (o.value(QLatin1String("hideUnplayable")).isBool())
        p.hideUnplayable = o.value(QLatin1String("hideUnplayable")).toBool();
    if (const QString c = o.value(QLatin1String("clock")).toString(); clocks().contains(c))
        p.clock = c;
    return p;
}

KioskPrefs KioskPrefs::load(const QString &profile)
{
    QFile f(path(profile));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QJsonDocument d = QJsonDocument::fromJson(f.readAll());
    return d.isObject() ? fromJson(d.object()) : KioskPrefs();
}

bool KioskPrefs::modify(const QString &profile, const std::function<void(KioskPrefs &)> &fn, QString *err)
{
    const QString file = path(profile);
    auto lock = lockForWrite(file, err);
    if (!lock)
        return false;
    KioskPrefs p = load(profile);
    fn(p);
    if (!mkpath(configDir(), err))
        return false;
    return atomicWrite(file, tb::toJson(p.toJson()), err);
}

QVariantMap KioskPrefs::toMap() const
{
    return {{QStringLiteral("columns"), columns},
            {QStringLiteral("sort"), sort},
            {QStringLiteral("titles"), titles},
            {QStringLiteral("hideUnplayable"), hideUnplayable},
            {QStringLiteral("clock"), clock}};
}

bool KioskPrefs::set(const QString &key, const QVariant &value)
{
    if (key == QLatin1String("columns")) {
        bool ok = false;
        const int n = value.toInt(&ok);
        if (!ok || n < kMinColumns || n > kMaxColumns)
            return false;
        columns = n;
    } else if (key == QLatin1String("sort")) {
        if (!sorts().contains(value.toString()))
            return false;
        sort = value.toString();
    } else if (key == QLatin1String("clock")) {
        if (!clocks().contains(value.toString()))
            return false;
        clock = value.toString();
    } else if (key == QLatin1String("titles")) {
        titles = value.toBool();
    } else if (key == QLatin1String("hideUnplayable")) {
        hideUnplayable = value.toBool();
    } else {
        return false;
    }
    return true;
}

} // namespace tb
