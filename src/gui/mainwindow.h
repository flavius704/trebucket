// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/inotify.h"

#include <QHash>
#include <QJsonObject>
#include <QMainWindow>
#include <QPointer>
#include <QSet>

#include <functional>

class QAction;
class QComboBox;
class QLineEdit;
class QMenu;
class QSocketNotifier;
class QSplitter;
class QSystemTrayIcon;
class QLabel;
class QTableView;
class QTimer;
class QToolButton;
class QWidget;

namespace tb {

class DetailsPane;
class EditDialog;
class ScreenshotGallery;
class Game;
class GameFilterProxy;
class GameModel;
class SessionManager;
class FrontBridge;
class GameKeys;
struct SessionInfo;
struct SyncReport;
class SyncRunner;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;
    // Saves the window state and quits without asking (SIGTERM/SIGINT).
    void shutdown();

protected:
    void closeEvent(QCloseEvent *e) override;

private:
    // Actions
    void play(const QString &folder, const QString &version = QString());
    // Stops a session; with processes.quitKeys the window steps aside first,
    // since the keys go to the window that has the focus.
    bool stopSession(const QString &folder, QString *err);
    // After the checks: starts the session (`update`: a remote game fetches
    // the server's changes first).
    void startSession(const QString &folder, const QString &version, bool update);
    // A remote game: asks the server whether it changed, offers the update,
    // then starts the session.
    void checkRemoteThenStart(const QString &folder, const QString &version);
    void browseRemote();
    void applyProjectile();
    void playSelected();
    void addGame();
    void newGame();
    void editGame(const QString &folder);
    void removeGame(const QString &folder);
    void openSettings(bool remoteTab = false);
    void showContextMenu(const QPoint &pos);
    void showHeaderMenu(const QPoint &pos);
    void openPath(const QString &path);
    // One gallery per game; `path` opens the viewer on that image.
    void openScreenshots(const QString &folder, const QString &path = QString());

    // Runs `trebucket <args> --json` in the background and shows the result.
    // `summarize` turns the JSON on stdout into the text shown on success.
    void runTool(const QString &title, QStringList args, const std::function<QString(const QJsonObject &)> &summarize,
                 bool showProgress = false);

    // State
    QString currentFolder() const;
    const Game *currentGame() const;
    void updateDetails();
    void updateSessions();
    // Takes requests from `trebucket serve` (Home Assistant): frontbridge.h.
    void startBridge();
    QString launchFromBridge(const QString &folder, const QString &version, const QString &profile, bool update);
    QMenu *discMenu(const SessionInfo &s, QWidget *parent);  // null: no discs to change
    void fillDiscMenu(const SessionInfo &s, QMenu *m);
    void onSessionEnded(const QString &folder, const QJsonObject &report);
    void onSessionEvent(const QString &folder, const QJsonObject &event);

    // Table layout, kept by column key in the settings file.
    void saveLayout();
    void restoreLayout();

    // inotify on library.json, trebucket.conf (both files), every game
    // folder and the sessions dir.
    void rewatch();
    void onInotify();
    void flushChanges();

    // The profile picker: hidden without profiles.json; "Who is playing?"
    // until one is picked here (the choice stays on this machine).
    void refreshProfiles();
    void switchProfile(const QString &id);
    void profileChanged();   // reloads what is kept per profile

    void setupTray();
    void saveWindowState();
    // The config folder changed: reload the library, layout and settings
    // from the new one.
    void applyConfigDir();

    // Offline play (core/localcopy.h): with a shared config folder, the
    // local copy is synced in the background at start, every minute and
    // when the config folder changes. The status bar says when the share
    // cannot be reached and lists the conflicts left for the user.
    void syncFinished(const SyncReport &r);
    void updateOfflineState();
    void showConflicts();

    GameModel *m_model = nullptr;
    GameFilterProxy *m_proxy = nullptr;
    QTableView *m_view = nullptr;
    DetailsPane *m_details = nullptr;
    SessionManager *m_sessions = nullptr;
    FrontBridge *m_bridge = nullptr;
    GameKeys *m_gameKeys = nullptr;
    QJsonObject m_bridgeStarting;   // {folder, title, status, progress} while one starts
    QSplitter *m_splitter = nullptr;
    QLineEdit *m_filter = nullptr;
    QComboBox *m_quick = nullptr;
    QComboBox *m_profile = nullptr;
    QAction *m_profileAction = nullptr;
    QString m_profileShown;         // the profile in use when the picker was filled
    QWidget *m_runningBar = nullptr;
    QSystemTrayIcon *m_tray = nullptr;
    QString m_configDir;            // the config folder the window shows
    bool m_layoutRestored = false;
    bool m_quitting = false;
    QString m_selectedBeforeReset;

    Inotify m_inotify;
    QSocketNotifier *m_notifier = nullptr;
    QHash<int, QString> m_watches;  // wd -> folder ("" = config dir, "\x01" = sessions dir,
                                    // "\x02" = default config dir holding the local settings)
    QTimer *m_debounce = nullptr;
    bool m_pendingLibrary = false;
    bool m_pendingSessions = false;
    bool m_pendingConfig = false;
    bool m_pendingProfiles = false;
    QSet<QString> m_pendingFolders;

    SyncRunner *m_sync = nullptr;
    QString m_onlineState;          // config reachable + the offline folders, at the last check
    QLabel *m_offlineLabel = nullptr;
    QToolButton *m_conflictsButton = nullptr;

    QSet<QString> m_remoteChecks;   // remote games being checked before a launch
    QHash<QString, QStringList> m_players;   // who plays a split game, until it launches
    QHash<QString, QPointer<EditDialog>> m_editors;
    QHash<QString, QPointer<ScreenshotGallery>> m_galleries;
};

} // namespace tb
