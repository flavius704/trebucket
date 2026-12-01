// SPDX-License-Identifier: EUPL-1.2
#include "shared/power.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QList>
#include <QMap>
#include <QPair>

namespace tb {

namespace {

QDBusMessage login1Call(const QString &method)
{
    return QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                                          QStringLiteral("org.freedesktop.login1.Manager"), method);
}

const QMap<QString, QString> &methods()
{
    static const QMap<QString, QString> m = {{QStringLiteral("suspend"), QStringLiteral("Suspend")},
                                             {QStringLiteral("reboot"), QStringLiteral("Reboot")},
                                             {QStringLiteral("poweroff"), QStringLiteral("PowerOff")}};
    return m;
}

} // namespace

Power::Power(QObject *parent) : QObject(parent) {}

bool Power::isAction(const QString &action) { return methods().contains(action); }

void Power::query()
{
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected())
        return;
    for (auto it = methods().begin(); it != methods().end(); ++it) {
        const QString action = it.key();
        auto *w = new QDBusPendingCallWatcher(bus.asyncCall(login1Call(QStringLiteral("Can") + it.value()), 2000), this);
        connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, action] {
            w->deleteLater();
            const QDBusPendingReply<QString> r = *w;
            const bool can = !r.isError() && r.value() == QLatin1String("yes");
            if (m_actions.value(action).toBool() != can || !m_actions.contains(action)) {
                m_actions.insert(action, can);
                Q_EMIT changed();
            }
        });
    }
}

void Power::run(const QString &action, std::function<void(const QString &)> done)
{
    if (!isAction(action)) {
        if (done)
            done(QStringLiteral("unknown power action '%1' (suspend, reboot or poweroff)").arg(action));
        return;
    }
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        if (done)
            done(QStringLiteral("no system bus"));
        return;
    }
    QDBusMessage call = login1Call(methods().value(action));
    call << false;   // not interactive: no polkit prompt
    auto *w = new QDBusPendingCallWatcher(bus.asyncCall(call, 10000), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [w, done] {
        w->deleteLater();
        if (done)
            done(w->isError() ? w->error().message() : QString());
    });
}

} // namespace tb
