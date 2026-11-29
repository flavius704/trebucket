// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/supervisor.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>

#include <functional>

class QLocalServer;
class QLocalSocket;
class QProcess;
class QTimer;

namespace tb {

// Starts session supervisors (`trebucket __supervise`) for the window or the
// kiosk, tracks every running session (also those started from the CLI,
// through the session registry) and serves launch requests from the CLI on
// guiSocketPath(). It needs only QtCore and QtNetwork.
//
// Supervisors run in their own session (setsid). When the window quits, the
// QProcess objects are leaked on purpose so the games keep running and
// their data is still saved.
class SessionManager : public QObject {
    Q_OBJECT
public:
    explicit SessionManager(QObject *parent = nullptr);
    ~SessionManager() override;

    // Takes the CLI's launch hand-offs on guiSocketPath(). Fails while
    // another window, kiosk or `trebucket serve` has them.
    bool listen(QString *err);
    // Requests on that socket besides "launch" (the kiosk's "volume"): the
    // handler answers through reply(), now or later (one line, then the
    // connection closes), and returns false when it does not know the
    // request either.
    using ExtraReply = std::function<void(const QJsonObject &)>;
    using ExtraHandler = std::function<bool(const QJsonObject &req, const ExtraReply &reply)>;
    void setExtraRequests(ExtraHandler handler) { m_extra = std::move(handler); }
    bool isListening() const { return m_server != nullptr; }

    // Starts a session. Returns false (with a message) if it cannot start.
    // `profile` empty: the one in use here (currentProfile()).
    // `update`: a remote game fetches what changed on the server first.
    // `players`: who plays a split game, as profile ids (core/players.h).
    // `network`: `launch --network=on|off` (core/gamenetwork.h).
    bool launch(const QString &folder, const QString &version, QString *err, QProcess **proc = nullptr,
                const QString &profile = QString(), bool update = false, const QStringList &players = {},
                std::optional<bool> network = {});
    // Asks the session of this game to stop (SIGTERM to its supervisor).
    bool stop(const QString &folder, QString *err);
    // Changes the disc of the game's session in the background (core/discs.h
    // changeDisc: drive "" for the default one, target next|previous|eject|N);
    // discChanged tells how it went. False (with a message) when it cannot
    // start: not running, or a change of that game still under way.
    bool changeDisc(const QString &folder, const QString &drive, const QString &target, QString *err);

    QList<SessionInfo> sessions() const { return m_sessions; }
    QSet<QString> busyFolders() const;  // running or being started
    std::optional<SessionInfo> sessionFor(const QString &folder) const;

    // `trebucket build prune` in the background, if archive/buildExpiryDays
    // is set: for the window and the kiosk at start.
    static void pruneKeptBuilds();

public Q_SLOTS:
    void refresh();

Q_SIGNALS:
    void sessionsChanged();
    // Events of supervisors started by this window (or for the CLI).
    void sessionEvent(const QString &folder, const QJsonObject &event);
    void sessionEnded(const QString &folder, const QJsonObject &report);
    void discChanged(const QString &folder, bool ok, const QString &message);

private:
    struct Proc {
        QProcess *proc = nullptr;
        QString folder;
        QString version;
        QByteArray buf;
        bool ended = false;
    };
    void onOutput(QProcess *p);
    void onFinished(QProcess *p);
    void onConnection();
    void handleRequest(QLocalSocket *sock, const QJsonObject &req);

    QHash<QProcess *, Proc> m_procs;
    ExtraHandler m_extra;
    QSet<QString> m_discChanges;
    QList<SessionInfo> m_sessions;
    QLocalServer *m_server = nullptr;
    QTimer *m_poll = nullptr;
};

} // namespace tb
