// SPDX-License-Identifier: EUPL-1.2
#include "activate.h"

#include "core/settings.h"
#include "core/util.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTimer>

namespace tb {

namespace {

const QString kKWin = QStringLiteral("org.kde.KWin");
const QString kScripting = QStringLiteral("org.kde.kwin.Scripting");

// KWin evaluates the file on a worker thread after run() returns, so the
// script is unloaded only after this long.
constexpr int kUnloadMs = 3000;

QDBusMessage scripting(const QString &method, const QVariantList &args)
{
    QDBusMessage m = QDBusMessage::createMethodCall(kKWin, QStringLiteral("/Scripting"), kScripting, method);
    m.setArguments(args);
    return m;
}

// KWin's script engine is picky: plain ES5 only (const, arrows and for-of
// make it unload the script without a word).
QByteArray kwinScript(qint64 pid)
{
    return QByteArrayLiteral("var pid = ") + QByteArray::number(pid) + QByteArrayLiteral(";\n"
        "var list = workspace.windowList();\n"
        "for (var i = 0; i < list.length; ++i) {\n"
        "    var w = list[i];\n"
        "    if (w.pid !== pid || !w.normalWindow)\n"
        "        continue;\n"
        "    if (w.minimized)\n"
        "        w.minimized = false;\n"
        "    workspace.activeWindow = w;\n"
        "    if (typeof workspace.raiseWindow === 'function')\n"
        "        workspace.raiseWindow(w);\n"
        "    break;\n"
        "}\n");
}

bool kwinActivate()
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.interface() || !bus.interface()->isServiceRegistered(kKWin))
        return false;
    const qint64 pid = QCoreApplication::applicationPid();
    // KWin reads the file itself, so it lives where KWin can see it.
    const QString dir = runtimeDir();
    QDir().mkpath(dir);
    const QString path = dir + QStringLiteral("/kiosk-activate-%1.js").arg(pid);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(kwinScript(pid)) < 0)
        return false;
    f.close();
    const QString plugin = QStringLiteral("trebucket-activate-%1").arg(pid);

    // A script left by a press moments ago would make loadScript fail (-1).
    // Calls on one connection arrive in order, so no need to wait for this.
    bus.call(scripting(QStringLiteral("unloadScript"), {plugin}), QDBus::NoBlock);
    auto *watch = new QDBusPendingCallWatcher(
        bus.asyncCall(scripting(QStringLiteral("loadScript"), {path, plugin})), qApp);
    QObject::connect(watch, &QDBusPendingCallWatcher::finished, qApp, [plugin](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<int> reply = *w;
        if (reply.isError() || reply.value() < 0)
            return;
        QDBusConnection bus = QDBusConnection::sessionBus();
        QDBusMessage run = QDBusMessage::createMethodCall(
            kKWin, QStringLiteral("/Scripting/Script%1").arg(reply.value()), QStringLiteral("org.kde.kwin.Script"),
            QStringLiteral("run"));
        bus.call(run, QDBus::NoBlock);
        QTimer::singleShot(kUnloadMs, qApp, [plugin] {
            QDBusConnection::sessionBus().call(scripting(QStringLiteral("unloadScript"), {plugin}), QDBus::NoBlock);
        });
    });
    return true;
}

bool swayActivate()
{
    if (qEnvironmentVariableIsEmpty("SWAYSOCK") || !codeExecutionAllowed())
        return false;
    return QProcess::startDetached(QStringLiteral("swaymsg"),
                                   {QStringLiteral("[pid=%1] focus").arg(QCoreApplication::applicationPid())});
}

} // namespace

bool compositorActivate()
{
    return kwinActivate() || swayActivate();
}

} // namespace tb
