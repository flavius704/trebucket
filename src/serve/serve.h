// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/profiles.h"
#include "core/remote.h"
#include "core/settings.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <memory>

class QFileSystemWatcher;
class QProcess;
class QTimer;

namespace tb {

class FileLock;
class FrontClient;
class Game;
class HttpServer;
class McpServer;
class SessionManager;
class SyncRunner;
struct HttpRequest;
struct HttpResponse;

// `trebucket serve`: the daemon. One per user and machine (a lock in the
// runtime dir). It can:
//  - run sessions: take the CLI's launch hand-offs (guiSocketPath()) like
//    the window does, so a game started from a terminal outlives it. A
//    window started later finds the socket taken and leaves it be; while a
//    window holds it, serve retries every few seconds;
//  - serve HTTP (serve/http): POST /mcp (the MCP server) and /api/v1 (the
//    library, covers, sessions; see docs and README);
//  - keep the local copy of a shared config in sync (localcopy.h).
// Its settings are serve/* in the local settings file (settings.h); a change
// to them is picked up while it runs. State: runtimeDir()/serve.json.
class ServeDaemon : public QObject {
public:
    struct Options {
        QString listen;          // overrides serve/listen and turns HTTP on
        bool noHttp = false;
        bool noSessions = false;
        bool quiet = false;      // no access log on stderr
    };
    explicit ServeDaemon(const Options &opt, QObject *parent = nullptr);
    ~ServeDaemon() override;

    bool start(QString *err);
    QJsonObject status() const;

private:
    struct Principal {
        bool ok = false;
        bool admin = false;
        bool viaKey = false;
        QString profile;   // empty with the key
        QString name;
        bool viaToken = false;
        bool ha = false;   // the Home Assistant key: control and reading only
    };
    void applySettings();
    // mDNS: `avahi-publish-service` (when installed) announces
    // _trebucket._tcp while HTTP listens beyond this machine, for Home
    // Assistant to find. Port 0: none.
    void announce(quint16 port);
    QProcess *m_announce = nullptr;
    quint16 m_announced = 0;
    void rewatch();
    void trySessions();
    void writeStatus();
    void log(const QString &line) const;
    void handle(const HttpRequest &req, const std::function<void(const HttpResponse &)> &respond);
    Principal authenticate(const HttpRequest &req, HttpResponse *refusal);
    static constexpr int kCliBusy = -2;    // runCli's code: too many running
    void runCli(const QStringList &args, const std::function<void(int, const QByteArray &, const QByteArray &)> &done);
    // Library::resolve opens every game; a client fetching a game's files
    // asks for one thousands of times. `*broken`: the library cannot be read.
    // mirrors: this machine's own remote games too (for Home Assistant only).
    std::optional<Game> findGame(const QString &id, QString *err, bool *broken, bool mirrors = false);
    // serveremote.cpp: the remote client's routes (false: not one of them).
    bool handleRemote(const HttpRequest &req, const Principal &who, const QString &rest,
                      const std::function<void(const HttpResponse &)> &respond);
    // servecontrol.cpp: /api/v1/control, the front end in use (the kiosk
    // or the window) through frontcontrol.h, for Home Assistant.
    bool handleControl(const HttpRequest &req, const Principal &who, const QString &rest,
                       const std::function<void(const HttpResponse &)> &respond);
    void startControl();
    void controlEvent(const QJsonObject &event);
    QJsonObject controlState() const;
    void answerPolls();
    struct ControlEvent {
        qint64 seq = 0;
        QJsonObject event;
    };
    struct Poll {
        qint64 after = 0;
        std::function<void(const HttpResponse &)> respond;
        QTimer *timer = nullptr;
    };
    FrontClient *m_front = nullptr;
    QList<ControlEvent> m_events;            // the latest ones
    qint64 m_seq = 0;
    QList<std::shared_ptr<Poll>> m_polls;
    qint64 bodyLimit(const HttpRequest &req);
    // What a client may download of a game (cover and every version's
    // files), by mirror path; recomputed when a client lists the files, and
    // after 10 minutes or a change to trebucket.json.
    const QHash<QString, RemoteFile> &fileSet(const Game &g);
    struct FileSet {
        qint64 at = 0;
        QDateTime docTime;
        QHash<QString, RemoteFile> files;
    };
    QHash<QString, FileSet> m_fileSets;
    void storeFileSet(const QString &folder, FileSet fs);
    QHash<QString, QString> m_gameFolders;   // id -> folder
    QDateTime m_gameFoldersTime;             // of the library file

    Options m_opt;
    std::unique_ptr<FileLock> m_lock;
    ServeSettings m_settings;
    bool m_applied = false;
    bool m_codeForbidden = false;
    HttpServer *m_http = nullptr;
    McpServer *m_mcp = nullptr;
    SessionManager *m_sessions = nullptr;
    SyncRunner *m_sync = nullptr;
    QFileSystemWatcher *m_watch = nullptr;
    QTimer *m_debounce = nullptr;
    QTimer *m_sessionRetry = nullptr;
    QString m_httpError, m_sessionsError, m_proxyError;
    QString m_started;
    struct Cached {
        Principal who;
        qint64 until = 0;
        QDateTime profilesTime;
    };
    QHash<QByteArray, Cached> m_authCache;
    QHash<QByteArray, qint64> m_authDenied;  // header hash -> until when
    QList<qint64> m_passwordChecks;          // when, recent ones
    int m_cliRunning = 0;
    int m_mcpRunning = 0;
};

// Sign-in tokens (POST /api/v1/login): tbt_<payload>.<HMAC-SHA256 of it and
// the profile's password hash, keyed with serveTokenSecret()>. A new password,
// or a new token secret, ends them; so does age, with serve/tokenDays. That is
// checked against when a token was made, so the setting applies to tokens out
// already. *expired: a genuine token, too old (not worth a failed sign-in: a
// client keeps asking until its owner signs in again). *expiresMs: when it
// ends, 0 for never.
QString makeSignInToken(const Profile &p);
std::optional<Profile> checkSignInToken(const QByteArray &token, bool *expired = nullptr, qint64 *expiresMs = nullptr);

// What runtimeDir()/serve.json says, if a daemon holds the lock.
struct ServeStatus {
    bool running = false;
    QJsonObject info;          // serve.json
    QString httpUrl() const;   // http://HOST:PORT, empty when not serving
};
ServeStatus serveStatus();

// Starts `trebucket serve` in the background (its output to
// runtimeDir()/serve.log).
bool startServeDetached(QString *err);

// XDG autostart: ~/.config/autostart/trebucket-serve.desktop.
QString serveAutostartFile();
bool serveAutostart();
bool setServeAutostart(bool on, QString *err);

// The CLI entry point.
int runServe(const ServeDaemon::Options &opt);

} // namespace tb
