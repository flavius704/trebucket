// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QDialog>
#include <QJsonObject>

#include <functional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QToolButton;

namespace tb {

struct ProfileOp;
class PadLevelEditor;

// Launcher-wide settings, all kept in the config folder. General: the
// config folder (switched at once), relative library paths, archive work
// root, logs kept, tray icon. Runners: runner names. Gamepad: each
// runner's default gamepad mapping (gamepad.json, saved with OK). Server: `trebucket
// serve` on this machine (its status, autostart, HTTP, listen address,
// trusted proxies, admin key generated at once). Profiles: who shares the
// library (changed at once) and who plays on this machine. Remote: the
// server this machine plays from (remote.json, this machine's; changed at
// once).
class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    // `beforeSwitch` runs before the config folder changes (to save the
    // window state into the old one), `afterSwitch` after (to reload).
    SettingsDialog(std::function<void()> beforeSwitch, std::function<void()> afterSwitch, QWidget *parent = nullptr);
    void accept() override;
    void showRemoteTab();

private:
    void loadSettings();       // every field, from the current config folder
    void changeConfigDir(bool reset);
    void addRunnerRow(const QString &name, const QString &path);
    void loadPadDefaults();
    void fillPadRunners(const QString &select);
    void showPadRunner();
    void storePadRunner();
    void updateKey();
    void updateServeStatus();
    void updateCodeExecution();
    QString selectedProfile() const;
    void reloadProfiles();
    void updateProfileButtons();
    // Reloads the list; shows the error, or the notes and moves if any.
    bool profileResult(const QString &title, const ProfileOp &op);
    void addProfileClicked();
    void removeProfileClicked();
    void passwordClicked();
    void updateRemote();
    void setRemoteUrl();
    void setRemoteDir(bool reset);
    void saveGamesDir();
    void reloadLibs();
    void showLib();
    void removeLibClicked();

    std::function<void()> m_beforeSwitch, m_afterSwitch;

    QTabWidget *m_tabs;
    QLineEdit *m_configDir;
    QLabel *m_configSource;
    QToolButton *m_change, *m_reset;
    QCheckBox *m_relative;
    QLineEdit *m_gamesDir;
    QLineEdit *m_workRoot;
    QComboBox *m_buildExpiry;
    QSpinBox *m_logs;
    QCheckBox *m_tray;
    QCheckBox *m_blockNetwork, *m_gameNetworkOverride;

    QTableWidget *m_runners;

    QComboBox *m_padRunner, *m_padMode;
    PadLevelEditor *m_padEditor;
    QLabel *m_padError;
    QJsonObject m_padDoc, m_padLoaded;   // gamepad.json as edited / as read
    QString m_padShown;                  // the runner the editor shows
    bool m_padLoading = false;

    QLineEdit *m_listen;
    QLineEdit *m_key;
    QToolButton *m_showKey, *m_genKey, *m_copyKey, *m_copyCmd;
    QCheckBox *m_serve, *m_sessions, *m_srvAutostart;
    QLineEdit *m_proxies;
    QSpinBox *m_tokenDays;
    QLabel *m_codeExec;
    QToolButton *m_forbidCode;
    QLabel *m_srvStatus;
    QToolButton *m_srvStart;

    QTableWidget *m_profiles;
    QToolButton *m_pRename, *m_pPassword, *m_pAdmin, *m_pUse, *m_pRemove;
    QLabel *m_pHere;
    QLabel *m_cmd;

    QTableWidget *m_libs;
    QPlainTextEdit *m_libText;
    QToolButton *m_libRemove;
    QLabel *m_libNote;

    QWidget *m_remoteTab;
    QLineEdit *m_rUrl, *m_rDir;
    QToolButton *m_rSetUrl, *m_rSignIn, *m_rSignOut, *m_rSend, *m_rBrowse;
    QLabel *m_rWho, *m_rPending;
    QCheckBox *m_rSyncSaves, *m_rKeepSources;
};

} // namespace tb
