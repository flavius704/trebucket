// SPDX-License-Identifier: EUPL-1.2
#include "settingsdialog.h"

#include "padleveleditor.h"
#include "remotedialog.h"
#include "cli/mcp.h"
#include "serve/http.h"
#include "serve/serve.h"
#include "core/library.h"
#include "core/libs.h"
#include "core/padmap.h"
#include "core/profiles.h"
#include "core/projectile.h"
#include "core/remote.h"
#include "core/settings.h"
#include "core/util.h"
#include "shared/remotejob.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QSystemTrayIcon>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace tb {

namespace {

QString expiryText(int days)
{
    if (days <= 0)
        return SettingsDialog::tr("Never");
    for (const int m : {1, 3, 6, 12})
        if (days == monthsToDays(m))
            return SettingsDialog::tr("%n month(s)", nullptr, m);
    if (days % 7 == 0 && days <= 12 * 7)
        return SettingsDialog::tr("%n week(s)", nullptr, days / 7);
    return SettingsDialog::tr("%n day(s)", nullptr, days);
}

QLabel *note(const QString &text)
{
    auto *l = new QLabel(text);
    l->setWordWrap(true);
    l->setEnabled(false);
    return l;
}

QToolButton *button(const QString &text, const QString &icon = QString())
{
    auto *b = new QToolButton;
    b->setText(text);
    if (!icon.isEmpty())
        b->setIcon(QIcon::fromTheme(icon));
    b->setToolButtonStyle(icon.isEmpty() ? Qt::ToolButtonTextOnly : Qt::ToolButtonTextBesideIcon);
    return b;
}


} // namespace

SettingsDialog::SettingsDialog(std::function<void()> beforeSwitch, std::function<void()> afterSwitch, QWidget *parent)
    : QDialog(parent), m_beforeSwitch(std::move(beforeSwitch)), m_afterSwitch(std::move(afterSwitch))
{
    setWindowTitle(tr("Settings"));
    auto *top = new QVBoxLayout(this);
    auto *tabs = m_tabs = new QTabWidget;
    top->addWidget(tabs);

    // ---- General ----------------------------------------------------------
    auto *general = new QWidget;
    auto *form = new QFormLayout(general);

    m_configDir = new QLineEdit;
    m_configDir->setReadOnly(true);
    m_change = button(tr("Change…"));
    m_reset = button(tr("Default"));
    m_reset->setToolTip(tr("Go back to %1").arg(defaultConfigDir()));
    auto *row = new QHBoxLayout;
    row->addWidget(m_configDir);
    row->addWidget(m_change);
    row->addWidget(m_reset);
    form->addRow(tr("Config folder:"), row);
    m_configSource = note(QString());
    form->addRow(m_configSource);
    connect(m_change, &QToolButton::clicked, this, [this] { changeConfigDir(false); });
    connect(m_reset, &QToolButton::clicked, this, [this] { changeConfigDir(true); });

    m_relative = new QCheckBox(tr("Store game folders relative to the config folder"));
    form->addRow(m_relative);
    form->addRow(note(tr("For a config folder that moves together with the games, e.g. both on one USB disk.")));

    m_gamesDir = new QLineEdit;
    m_gamesDir->setPlaceholderText(tr("Asked for at the first projectile"));
    auto *gamesBrowse = button(tr("Browse…"));
    auto *gamesRow = new QHBoxLayout;
    gamesRow->addWidget(m_gamesDir);
    gamesRow->addWidget(gamesBrowse);
    form->addRow(tr("Games folder:"), gamesRow);
    form->addRow(note(tr("Where projectiles build their game folders.")));
    connect(gamesBrowse, &QToolButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, tr("Games folder"), m_gamesDir->text());
        if (!dir.isEmpty())
            m_gamesDir->setText(dir);
    });

    m_workRoot = new QLineEdit;
    m_workRoot->setPlaceholderText(defaultWorkRoot());
    auto *wrow = new QHBoxLayout;
    wrow->addWidget(m_workRoot);
    auto *browse = button(QStringLiteral("…"));
    wrow->addWidget(browse);
    connect(browse, &QToolButton::clicked, this, [this] {
        const QString d = QFileDialog::getExistingDirectory(this, tr("Work root"),
                                                            m_workRoot->text().isEmpty() ? defaultWorkRoot() : m_workRoot->text());
        if (!d.isEmpty())
            m_workRoot->setText(d);
    });
    form->addRow(tr("Archive work root:"), wrow);
    form->addRow(note(tr("Archive-mode games are built here from their layers: a throwaway work dir per session, "
                         "or, for versions that keep their build, <game>@<version> kept between launches. Use a "
                         "fast local disk with room for the largest game. A version's own workRoot overrides this.")));

    m_buildExpiry = new QComboBox;
    for (const int d : buildExpiryChoices())
        m_buildExpiry->addItem(expiryText(d), d);
    form->addRow(tr("Remove kept builds not launched for:"), m_buildExpiry);
    form->addRow(note(tr("Counted from the last launch on this machine; checked when trebucket starts and at each "
                         "launch. A build in use is never removed. `trebucket build list` shows them all.")));

    m_logs = new QSpinBox;
    m_logs->setRange(1, 10000);
    form->addRow(tr("Session logs kept per version:"), m_logs);

    m_tray = new QCheckBox(tr("Show a tray icon (closing the window then keeps trebucket in the tray)"));
    m_tray->setEnabled(QSystemTrayIcon::isSystemTrayAvailable());
    form->addRow(m_tray);

    m_blockNetwork = new QCheckBox(tr("Don't let games reach the network"));
    form->addRow(m_blockNetwork);
    form->addRow(note(tr("Games start cut off the internet and the LAN (only loopback is left), against telemetry "
                         "and the like; trebucket and the rest of the system keep the network. It needs "
                         "unprivileged user namespaces: where the system has them off, games do not start. A game "
                         "or version whose trebucket.json says \"network\": false is cut off either way.")));
    m_gameNetworkOverride = new QCheckBox(tr("Let a game's own config give it the network"));
    m_gameNetworkOverride->setToolTip(tr("A game or version saying \"network\": true in its trebucket.json, or "
                                         "launched with --network=on, still reaches the network"));
    auto *overrideRow = new QHBoxLayout;
    overrideRow->addSpacing(24);
    overrideRow->addWidget(m_gameNetworkOverride);
    form->addRow(overrideRow);
    connect(m_blockNetwork, &QCheckBox::toggled, m_gameNetworkOverride, &QCheckBox::setEnabled);
    tabs->addTab(general, tr("General"));

    // ---- Runners -----------------------------------------------------------
    auto *rw = new QWidget;
    auto *rl = new QVBoxLayout(rw);
    rl->addWidget(note(tr("Runner names map to programs. A game's wine.binary (default \"wine\") and "
                          "any executable or pre/post program written without a '/' are looked up here first, then "
                          "in PATH, so trebucket.json names a runner instead of a path. "
                          "For wine the path may also be a Wine or Proton build folder.")));
    m_runners = new QTableWidget(0, 2);
    m_runners->setHorizontalHeaderLabels({tr("Name"), tr("Program or folder")});
    m_runners->horizontalHeader()->setStretchLastSection(true);
    m_runners->verticalHeader()->hide();
    m_runners->setSelectionBehavior(QAbstractItemView::SelectRows);
    rl->addWidget(m_runners);
    auto *rb = new QHBoxLayout;
    auto *add = button(tr("Add"), QStringLiteral("list-add"));
    auto *pick = button(tr("Browse…"), QStringLiteral("document-open"));
    auto *del = button(tr("Remove"), QStringLiteral("list-remove"));
    rb->addWidget(add);
    rb->addWidget(pick);
    rb->addWidget(del);
    rb->addStretch();
    rl->addLayout(rb);
    connect(add, &QToolButton::clicked, this, [this] {
        addRunnerRow(m_runners->rowCount() == 0 ? QStringLiteral("wine") : QString(), QString());
        const int r = m_runners->rowCount() - 1;
        m_runners->setCurrentCell(r, r == 0 ? 1 : 0);
        m_runners->editItem(m_runners->currentItem());
    });
    connect(pick, &QToolButton::clicked, this, [this] {
        int r = m_runners->currentRow();
        if (r < 0) {
            addRunnerRow(m_runners->rowCount() == 0 ? QStringLiteral("wine") : QString(), QString());
            r = m_runners->rowCount() - 1;
        }
        const QString f = QFileDialog::getOpenFileName(this, tr("Runner program"), m_runners->item(r, 1)->text());
        if (!f.isEmpty())
            m_runners->item(r, 1)->setText(f);
    });
    connect(del, &QToolButton::clicked, this, [this] {
        if (m_runners->currentRow() >= 0)
            m_runners->removeRow(m_runners->currentRow());
    });
    tabs->addTab(rw, tr("Runners"));

    // ---- Gamepad -----------------------------------------------------------
    auto *gw = new QWidget;
    auto *gl = new QVBoxLayout(gw);
    gl->addWidget(note(tr("Default gamepad mappings by runner, in gamepad.json in the config folder. Only games "
                          "with a gamepad mapping (their Gamepad tab, even an empty one) use them; the game's and "
                          "the version's own settings go on top. Saved with OK.")));
    auto *gf = new QFormLayout;
    m_padRunner = new QComboBox;
    m_padMode = new QComboBox;
    m_padMode->addItem(tr("No default"));
    m_padMode->addItem(tr("Default mapping"));
    gf->addRow(tr("Runner:"), m_padRunner);
    gf->addRow(tr("Default:"), m_padMode);
    gl->addLayout(gf);
    m_padError = new QLabel;
    m_padError->setWordWrap(true);
    m_padError->setStyleSheet(QStringLiteral("color: palette(bright-text); background: #b03030; padding: 2px"));
    m_padError->hide();
    gl->addWidget(m_padError);
    m_padEditor = new PadLevelEditor;
    gl->addWidget(m_padEditor, 1);
    tabs->addTab(gw, tr("Gamepad"));
    connect(m_padRunner, &QComboBox::currentIndexChanged, this, [this] {
        if (m_padLoading)
            return;
        if (m_padRunner->currentData().toString().isEmpty()) {
            // "Other runner…"
            bool ok = false;
            const QString name = QInputDialog::getText(this, tr("Gamepad default"),
                                                       tr("Runner name (as in a version's runner, or a custom "
                                                          "version's executable name):"),
                                                       QLineEdit::Normal, QString(), &ok).trimmed();
            m_padLoading = true;
            fillPadRunners(ok && !name.isEmpty() ? name : m_padShown);
            m_padLoading = false;
        }
        storePadRunner();
        showPadRunner();
    });
    connect(m_padMode, &QComboBox::currentIndexChanged, this, [this] {
        if (m_padLoading)
            return;
        m_padEditor->setEnabled(m_padMode->currentIndex() == 1);
        storePadRunner();
    });
    connect(m_padEditor, &PadLevelEditor::changed, this, &SettingsDialog::storePadRunner);

    // ---- Profiles ----------------------------------------------------------
    auto *pw = new QWidget;
    auto *pl = new QVBoxLayout(pw);
    pl->addWidget(note(tr("People who share this library. Each profile has its own saves, play time and screenshots; "
                          "with two or more, a game starts only once this machine knows who is playing. The list "
                          "lives in the config folder; who plays here stays on this machine. Changes here apply at "
                          "once. Passwords are for playing from another machine and are not asked for here.")));
    m_profiles = new QTableWidget(0, 4);
    m_profiles->setHorizontalHeaderLabels({tr("Name"), tr("Id"), tr("Admin"), tr("Password")});
    m_profiles->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_profiles->verticalHeader()->hide();
    m_profiles->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_profiles->setSelectionMode(QAbstractItemView::SingleSelection);
    m_profiles->setEditTriggers(QAbstractItemView::NoEditTriggers);
    pl->addWidget(m_profiles);
    auto *prow = new QHBoxLayout;
    auto *pAdd = button(tr("Add…"), QStringLiteral("list-add"));
    m_pRename = button(tr("Rename…"));
    m_pPassword = button(tr("Password…"));
    m_pAdmin = button(tr("Admin"));
    m_pAdmin->setCheckable(true);
    m_pUse = button(tr("Plays here"), QStringLiteral("user-identity"));
    m_pRemove = button(tr("Remove…"), QStringLiteral("list-remove"));
    for (QToolButton *b : {pAdd, m_pRename, m_pPassword, m_pAdmin, m_pUse})
        prow->addWidget(b);
    prow->addStretch();
    prow->addWidget(m_pRemove);
    pl->addLayout(prow);
    m_pHere = note(QString());
    pl->addWidget(m_pHere);
    connect(m_profiles, &QTableWidget::itemSelectionChanged, this, &SettingsDialog::updateProfileButtons);
    connect(pAdd, &QToolButton::clicked, this, &SettingsDialog::addProfileClicked);
    connect(m_pRename, &QToolButton::clicked, this, [this] {
        const QString id = selectedProfile();
        const Profile *p = Profiles::loadOrEmpty().find(id);
        bool ok = false;
        const QString name = QInputDialog::getText(this, tr("Rename profile"), tr("Name (the id %1 stays):").arg(id),
                                                   QLineEdit::Normal, p ? p->displayName() : QString(), &ok);
        if (ok && !name.trimmed().isEmpty())
            profileResult(tr("Rename profile"), renameProfile(id, name.trimmed()));
    });
    connect(m_pPassword, &QToolButton::clicked, this, &SettingsDialog::passwordClicked);
    connect(m_pAdmin, &QToolButton::clicked, this, [this](bool on) {
        profileResult(tr("Admin"), setProfileAdmin(selectedProfile(), on));
    });
    connect(m_pUse, &QToolButton::clicked, this, [this] {
        qunsetenv("TREBUCKET_PROFILE");   // the pick here wins over a --profile given to the window
        setLocalProfile(selectedProfile());
        reloadProfiles();
    });
    connect(m_pRemove, &QToolButton::clicked, this, &SettingsDialog::removeProfileClicked);
    tabs->addTab(pw, tr("Profiles"));

    // ---- Libraries ---------------------------------------------------------
    auto *lw = new QWidget;
    auto *ll = new QVBoxLayout(lw);
    ll->addWidget(note(tr("Shared libraries: files many games use, such as a DirectDraw wrapper, kept once in the "
                          "config folder and taken into a version as a layer. Projectiles install them, and always "
                          "ask first. Bundled ones come with trebucket and cannot be removed.")));
    m_libs = new QTableWidget(0, 4);
    m_libs->setHorizontalHeaderLabels({tr("Name"), tr("Version"), tr("Kind"), tr("Used by")});
    m_libs->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_libs->verticalHeader()->hide();
    m_libs->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_libs->setSelectionMode(QAbstractItemView::SingleSelection);
    m_libs->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ll->addWidget(m_libs, 1);
    m_libText = new QPlainTextEdit;
    m_libText->setReadOnly(true);
    m_libText->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_libText->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    ll->addWidget(m_libText, 2);
    auto *lrow = new QHBoxLayout;
    m_libNote = note(QString());
    lrow->addWidget(m_libNote, 1);
    m_libRemove = button(tr("Remove…"), QStringLiteral("list-remove"));
    lrow->addWidget(m_libRemove);
    ll->addLayout(lrow);
    connect(m_libs, &QTableWidget::itemSelectionChanged, this, &SettingsDialog::showLib);
    connect(m_libRemove, &QToolButton::clicked, this, &SettingsDialog::removeLibClicked);
    tabs->addTab(lw, tr("Libraries"));

    // ---- Server ------------------------------------------------------------
    // `trebucket serve`: this machine's own settings (serve/*), which a
    // running daemon picks up at once.
    auto *mw = new QWidget;
    auto *mf = new QFormLayout(mw);
    m_srvStatus = note(QString());
    m_srvStatus->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_srvStart = button(tr("Start now"), QStringLiteral("media-playback-start"));
    auto *srow = new QHBoxLayout;
    srow->addWidget(m_srvStatus, 1);
    srow->addWidget(m_srvStart);
    mf->addRow(tr("Status:"), srow);
    connect(m_srvStart, &QToolButton::clicked, this, [this] {
        QString err;
        if (!startServeDetached(&err))
            QMessageBox::warning(this, tr("Server"), err);
        else
            QTimer::singleShot(1500, this, &SettingsDialog::updateServeStatus);
    });
    m_srvAutostart = new QCheckBox(tr("Start the server when I log in"));
    mf->addRow(m_srvAutostart);
    mf->addRow(note(tr("`trebucket serve` runs in the background: it takes launches from the command line and "
                       "the network, keeps the offline copy in sync and serves the library over HTTP. On a "
                       "machine without a desktop (a NAS) run it from the service manager: dist/ has an OpenRC "
                       "script and a systemd user unit.")));

    m_sessions = new QCheckBox(tr("Launch games on this machine when asked (command line, network)"));
    mf->addRow(m_sessions);
    m_codeExec = note(QString());
    m_forbidCode = button(tr("Forbid…"), QStringLiteral("dialog-warning"));
    auto *crow = new QHBoxLayout;
    crow->addWidget(m_codeExec, 1);
    crow->addWidget(m_forbidCode);
    mf->addRow(tr("Code execution:"), crow);
    connect(m_forbidCode, &QToolButton::clicked, this, [this] {
        const auto answer = QMessageBox::warning(
            this, tr("Forbid code execution"),
            tr("This machine will not run anything again: no game, no hook, no external program. The server only "
               "hands out files, so that a stolen key or password reaches the library and no further.\n\n"
               "trebucket cannot undo this: only editing %1 by hand allows it again.").arg(localSettingsFile()),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
        if (answer != QMessageBox::Yes)
            return;
        QString err;
        if (!forbidCodeExecution(&err))
            QMessageBox::warning(this, tr("Forbid code execution"), err);
        updateCodeExecution();
    });
    m_serve = new QCheckBox(tr("Serve HTTP (the library API%1)").arg(mcpBuiltIn() ? tr(" and MCP") : QString()));
    mf->addRow(m_serve);
    m_listen = new QLineEdit;
    m_listen->setPlaceholderText(defaultServeListen());
    mf->addRow(tr("Listen on:"), m_listen);
    mf->addRow(note(tr("HOST:PORT. 127.0.0.1 is this machine only; 0.0.0.0 (or a LAN or tailnet address) lets other "
                       "machines in. Plain HTTP, for the LAN only: don't open it to the internet, where a stolen password "
                       "lets anyone run programs on this machine.")));
    m_proxies = new QLineEdit;
    m_proxies->setPlaceholderText(tr("none"));
    mf->addRow(tr("Trusted proxies:"), m_proxies);
    m_tokenDays = new QSpinBox;
    m_tokenDays->setRange(0, kMaxTokenDays);
    m_tokenDays->setSpecialValueText(tr("never"));
    m_tokenDays->setSuffix(tr(" days"));
    mf->addRow(tr("Sign-ins expire after:"), m_tokenDays);
    mf->addRow(note(tr("Addresses or CIDRs (comma separated) of reverse proxies whose X-Forwarded-For names the "
                       "real client, for sign-in throttling and the log.")));

    m_key = new QLineEdit;
    m_key->setReadOnly(true);
    m_key->setEchoMode(QLineEdit::Password);
    m_key->setPlaceholderText(tr("no key yet"));
    m_showKey = button(tr("Show"));
    m_showKey->setCheckable(true);
    m_genKey = button(QString());
    m_copyKey = button(tr("Copy"), QStringLiteral("edit-copy"));
    auto *krow = new QHBoxLayout;
    krow->addWidget(m_key);
    krow->addWidget(m_showKey);
    krow->addWidget(m_genKey);
    krow->addWidget(m_copyKey);
    mf->addRow(tr("Admin key:"), krow);
    mf->addRow(note(tr("A bearer key with full access%1. Profiles with a password sign in with their name and "
                       "password, without it.")
                        .arg(mcpBuiltIn() ? tr(" (MCP needs it)") : QString())));
    connect(m_showKey, &QToolButton::toggled, this,
            [this](bool on) { m_key->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password); });
    connect(m_genKey, &QToolButton::clicked, this, [this] {
        if (!serveKey().isEmpty()
            && QMessageBox::question(this, tr("Regenerate key"),
                                     tr("Clients using the current key are locked out until they get the new one "
                                        "(a running server switches at once). Regenerate?"))
                   != QMessageBox::Yes)
            return;
        generateServeKey();
        updateKey();
    });
    connect(m_copyKey, &QToolButton::clicked, this, [] { QApplication::clipboard()->setText(serveKey()); });

    m_cmd = note(QString());
    m_cmd->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_copyCmd = button(tr("Copy command with key"), QStringLiteral("edit-copy"));
    if (mcpBuiltIn()) {
        mf->addRow(tr("Claude Code:"), m_cmd);
        mf->addRow(QString(), m_copyCmd);
    } else {
        m_cmd->hide();
        m_copyCmd->hide();
    }
    const auto url = [this] {
        QString l = m_listen->text().trimmed();
        if (l.isEmpty())
            l = defaultServeListen();
        if (!l.contains(QLatin1Char(':')))
            l = QStringLiteral("127.0.0.1:") + l;
        if (l.startsWith(QLatin1String("0.0.0.0:")) || l.startsWith(QLatin1String("*:")))
            l = QStringLiteral("HOST") + l.mid(l.indexOf(QLatin1Char(':')));
        return QStringLiteral("http://%1/mcp").arg(l);
    };
    const auto updateCmd = [this, url] { m_cmd->setText(mcpClaudeCommand(url(), QStringLiteral("<key>"))); };
    connect(m_listen, &QLineEdit::textChanged, this, updateCmd);
    connect(m_copyCmd, &QToolButton::clicked, this,
            [url] { QApplication::clipboard()->setText(mcpClaudeCommand(url(), serveKey())); });
    tabs->addTab(mw, tr("Server"));

    // ---- Remote ------------------------------------------------------------
    // Playing from another machine's server: remote.json, applied at once.
    m_remoteTab = new QWidget;
    auto *rf = new QFormLayout(m_remoteTab);
    rf->addRow(note(tr("Play games from another machine's trebucket server: its games join this library, their "
                       "files are downloaded when first played, and saves and play time go to your profile there. "
                       "These settings are this machine's and apply at once.")));
    m_rUrl = new QLineEdit;
    m_rUrl->setPlaceholderText(QStringLiteral("http://nas:7480"));
    m_rSetUrl = button(tr("Set"));
    auto *urow = new QHBoxLayout;
    urow->addWidget(m_rUrl);
    urow->addWidget(m_rSetUrl);
    rf->addRow(tr("Server:"), urow);
    connect(m_rSetUrl, &QToolButton::clicked, this, &SettingsDialog::setRemoteUrl);
    connect(m_rUrl, &QLineEdit::returnPressed, this, &SettingsDialog::setRemoteUrl);
    m_rWho = new QLabel;
    m_rWho->setWordWrap(true);
    m_rSignIn = button(tr("Sign in…"), QStringLiteral("system-users"));
    m_rSignOut = button(tr("Sign out"));
    auto *wrow2 = new QHBoxLayout;
    wrow2->addWidget(m_rWho, 1);
    wrow2->addWidget(m_rSignIn);
    wrow2->addWidget(m_rSignOut);
    rf->addRow(tr("Signed in:"), wrow2);
    connect(m_rSignIn, &QToolButton::clicked, this, [this] {
        remoteSignInDialog(this);
        updateRemote();
    });
    connect(m_rSignOut, &QToolButton::clicked, this, [this] {
        runRemoteJob(this, {QStringLiteral("logout")}, {}, 10000, [this](const RemoteJobResult &r) {
            if (!r.ok)
                QMessageBox::warning(this, tr("Sign out"), r.message);
            updateRemote();
        });
    });
    m_rBrowse = button(tr("Games on the server…"), QStringLiteral("network-server"));
    rf->addRow(QString(), m_rBrowse);
    connect(m_rBrowse, &QToolButton::clicked, this, [this] {
        RemoteLibraryDialog d(this);
        d.exec();
    });

    m_rSyncSaves = new QCheckBox(tr("Sync saves with the server (before and after each session)"));
    rf->addRow(m_rSyncSaves);
    m_rKeepSources = new QCheckBox(tr("Keep downloaded sources (off: deleted once the game is built)"));
    rf->addRow(m_rKeepSources);
    rf->addRow(note(tr("Without the sources, a change on the server is downloaded whole again, and a deleted "
                       "build too. Folder-mode games are a plain copy either way: played in place, their saves "
                       "not synced.")));
    const auto setFlag = [this](bool keep, bool on) {
        QString err;
        if (!RemoteConfig::modify(
                [&](RemoteConfig &c, QString *) {
                    (keep ? c.keepSources : c.syncSaves) = on;
                    return true;
                },
                &err))
            QMessageBox::warning(this, tr("Remote"), err);
    };
    connect(m_rSyncSaves, &QCheckBox::clicked, this, [setFlag](bool on) { setFlag(false, on); });
    connect(m_rKeepSources, &QCheckBox::clicked, this, [setFlag](bool on) { setFlag(true, on); });

    m_rDir = new QLineEdit;
    m_rDir->setReadOnly(true);
    auto *rdChange = button(tr("Change…"));
    auto *rdReset = button(tr("Default"));
    auto *drow = new QHBoxLayout;
    drow->addWidget(m_rDir);
    drow->addWidget(rdChange);
    drow->addWidget(rdReset);
    rf->addRow(tr("Games go to:"), drow);
    rf->addRow(note(tr("For games added from now on; those added already stay where they are.")));
    connect(rdChange, &QToolButton::clicked, this, [this] { setRemoteDir(false); });
    connect(rdReset, &QToolButton::clicked, this, [this] { setRemoteDir(true); });

    m_rPending = note(QString());
    m_rSend = button(tr("Send now"), QStringLiteral("mail-send"));
    auto *prow2 = new QHBoxLayout;
    prow2->addWidget(m_rPending, 1);
    prow2->addWidget(m_rSend);
    rf->addRow(prow2);
    connect(m_rSend, &QToolButton::clicked, this, [this] {
        m_rSend->setEnabled(false);
        runRemoteJob(this, {QStringLiteral("sync")}, {}, 120000, [this](const RemoteJobResult &r) {
            m_rSend->setEnabled(true);
            if (!r.ok) {
                QStringList errs;
                for (const QJsonValue &e : r.out.toObject().value(QLatin1String("errors")).toArray())
                    errs << e.toString();
                QMessageBox::warning(this, tr("Send now"),
                                     errs.isEmpty() ? tr("The server cannot be reached; it is tried again every minute.")
                                                    : errs.join(QLatin1Char('\n')));
            }
            updateRemote();
        });
    });
    tabs->addTab(m_remoteTab, tr("Remote"));

    auto *statusTimer = new QTimer(this);
    connect(statusTimer, &QTimer::timeout, this, &SettingsDialog::updateServeStatus);
    connect(statusTimer, &QTimer::timeout, this, &SettingsDialog::updateRemote);
    statusTimer->start(3000);

    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(bb, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &SettingsDialog::reject);
    top->addWidget(bb);

    loadSettings();
    updateCmd();
    resize(680, sizeHint().height());
}

void SettingsDialog::loadSettings()
{
    reloadProfiles();
    reloadLibs();
    m_configDir->setText(configDir());
    const QString src = configDirSource();
    const bool env = src == QLatin1String("env");
    m_change->setEnabled(!env);
    m_reset->setEnabled(!env && src != QLatin1String("default"));
    m_configSource->setText(
        env ? tr("Set by $TREBUCKET_CONFIG_DIR (or --config-dir) for this run; start without it to change the folder here.")
            : src == QLatin1String("pointer")
                ? tr("Holds library.json and all settings (trebucket.conf); %1 only points here.").arg(localSettingsFile())
                : tr("Holds library.json and all settings (trebucket.conf)."));
    m_relative->setChecked(relativeLibraryPaths());
    m_gamesDir->setText(setting(QStringLiteral("library/gamesDir")).toString());
    m_workRoot->setText(setting(QStringLiteral("archive/workRoot")).toString());
    {
        const int days = buildExpiryDays();
        if (m_buildExpiry->findData(days) < 0)   // set to another count with `trebucket config build-expiry`
            m_buildExpiry->addItem(expiryText(days), days);
        m_buildExpiry->setCurrentIndex(qMax(0, m_buildExpiry->findData(days)));
    }
    m_logs->setValue(logsToKeep());
    m_tray->setChecked(setting(QStringLiteral("gui/tray"), false).toBool());
    m_blockNetwork->setChecked(gamesNetworkBlocked());
    m_gameNetworkOverride->setChecked(gamesMayLiftNetworkBlock());
    m_gameNetworkOverride->setEnabled(m_blockNetwork->isChecked());
    m_runners->setRowCount(0);
    const auto rmap = runners();
    for (auto it = rmap.cbegin(); it != rmap.cend(); ++it)
        addRunnerRow(it.key(), it.value());
    loadPadDefaults();
    const ServeSettings srv = serveSettings();
    m_serve->setChecked(srv.http);
    m_listen->setText(srv.listen == defaultServeListen() ? QString() : srv.listen);
    m_proxies->setText(srv.trustedProxies.join(QStringLiteral(", ")));
    m_sessions->setChecked(srv.sessions);
    m_tokenDays->setValue(srv.tokenDays);
    updateCodeExecution();
    m_srvAutostart->setChecked(serveAutostart());
    updateKey();
    updateServeStatus();
    m_rUrl->setText(RemoteConfig::load().url);
    updateRemote();
}

void SettingsDialog::showRemoteTab() { m_tabs->setCurrentWidget(m_remoteTab); }

// ---- remote ------------------------------------------------------------------------

void SettingsDialog::updateRemote()
{
    QString err;
    const RemoteConfig cfg = RemoteConfig::load(&err);
    const QString here = currentProfile();
    const RemoteSignIn *s = cfg.signIn(here);
    if (!err.isEmpty())
        m_rWho->setText(err);
    else if (cfg.url.isEmpty())
        m_rWho->setText(tr("no server set"));
    else if (!s)
        m_rWho->setText(here.isEmpty() ? tr("no") : tr("%1 is not signed in").arg(here));
    else {
        const QString as = s->key ? tr("with the server's admin key")
                                  : tr("as %1%2").arg(s->name.isEmpty() ? s->profile : s->name,
                                                      s->admin ? tr(" (admin)") : QString());
        m_rWho->setText(here.isEmpty() ? as : tr("%1, %2").arg(here, as));
    }
    m_rSetUrl->setEnabled(err.isEmpty());
    m_rSignIn->setEnabled(!cfg.url.isEmpty() && (here.isEmpty() || !profileState().needsPick()));
    m_rSignOut->setEnabled(s != nullptr);
    m_rBrowse->setEnabled(s != nullptr);
    m_rSyncSaves->setChecked(cfg.syncSaves);
    m_rKeepSources->setChecked(cfg.keepSources);
    m_rDir->setText(cfg.mirrorRoot());
    const bool pending = remoteHasPending();
    m_rPending->setText(pending ? tr("Some saves or play time wait for the server (sent every minute while trebucket "
                                     "runs).")
                                : QString());
    m_rPending->setVisible(pending);
    m_rSend->setVisible(pending);
}

void SettingsDialog::setRemoteUrl()
{
    const QString text = m_rUrl->text().trimmed();
    QString url;
    if (!text.isEmpty()) {
        const QUrl u(text.contains(QLatin1String("://")) ? text : QStringLiteral("http://") + text);
        if (!u.isValid() || (u.scheme() != QLatin1String("http") && u.scheme() != QLatin1String("https"))
            || u.host().isEmpty()) {
            QMessageBox::warning(this, tr("Remote"), tr("Not an http(s) address: %1").arg(text));
            return;
        }
        url = u.toString(QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::StripTrailingSlash);
    }
    const RemoteConfig cfg = RemoteConfig::load();
    if (url == cfg.url) {
        m_rUrl->setText(url);
        return;
    }
    if (!cfg.signIns.isEmpty()
        && QMessageBox::question(this, tr("Remote"),
                                 tr("Changing the server signs every profile on this machine out. The games added "
                                    "from %1 stay, but cannot be updated or synced until it is set back.")
                                     .arg(cfg.url))
               != QMessageBox::Yes) {
        m_rUrl->setText(cfg.url);
        return;
    }
    QString err;
    if (!RemoteConfig::modify(
            [&](RemoteConfig &c, QString *) {
                if (c.url != url)
                    c.signIns.clear();   // the old server's
                c.url = url;
                return true;
            },
            &err))
        QMessageBox::warning(this, tr("Remote"), err);
    m_rUrl->setText(url);
    updateRemote();
    if (!url.isEmpty() && RemoteConfig::load().signIns.isEmpty() && remoteSignInDialog(this))
        updateRemote();
}

void SettingsDialog::setRemoteDir(bool reset)
{
    QString dir;
    if (!reset) {
        dir = QFileDialog::getExistingDirectory(this, tr("Folder for games from the server"), m_rDir->text());
        if (dir.isEmpty())
            return;
    }
    QString err;
    if (!RemoteConfig::modify(
            [&](RemoteConfig &c, QString *) {
                c.dir = dir;
                return true;
            },
            &err))
        QMessageBox::warning(this, tr("Remote"), err);
    updateRemote();
}

void SettingsDialog::changeConfigDir(bool reset)
{
    QString target = defaultConfigDir();
    if (!reset) {
        target = QFileDialog::getExistingDirectory(this, tr("Config folder"), configDir());
        if (target.isEmpty())
            return;
    }
    if (canonicalFolder(target) == canonicalFolder(configDir()))
        return;
    bool useExisting = false, replace = false;
    if (configDirHasConfig(target)) {
        QMessageBox box(QMessageBox::Question, tr("Config folder"),
                        tr("%1 already holds a trebucket library or settings.").arg(target), QMessageBox::Cancel, this);
        box.setInformativeText(tr("Use them as they are, or replace them with the current library and settings?"));
        auto *use = box.addButton(tr("Use existing"), QMessageBox::AcceptRole);
        auto *rep = box.addButton(tr("Replace"), QMessageBox::DestructiveRole);
        box.setDefaultButton(use);
        box.exec();
        if (box.clickedButton() == use)
            useExisting = true;
        else if (box.clickedButton() == rep)
            replace = true;
        else
            return;
    }
    // Edits of the simple fields made so far belong to the current folder
    // and travel with a copy. The other tabs show the new folder's values
    // after the switch.
    setSetting(QStringLiteral("logs/keep"), m_logs->value());
    setSetting(QStringLiteral("gui/tray"), m_tray->isChecked());
    setSetting(QStringLiteral("network/blockGames"), m_blockNetwork->isChecked() ? QVariant(true) : QVariant());
    setSetting(QStringLiteral("network/allowGameOverride"), m_gameNetworkOverride->isChecked() ? QVariant(true) : QVariant());
    if (m_relative->isChecked() != relativeLibraryPaths())
        setSetting(QStringLiteral("library/relativePaths"), m_relative->isChecked());
    saveGamesDir();
    if (m_beforeSwitch)
        m_beforeSwitch();
    const SwitchResult r = switchConfigDir(reset ? QString() : target, useExisting, replace);
    if (!r.ok) {
        QMessageBox::warning(this, tr("Config folder"), r.error);
        return;
    }
    if (m_afterSwitch)
        m_afterSwitch();
    loadSettings();
}

void SettingsDialog::saveGamesDir()
{
    const QString dir = m_gamesDir->text().trimmed();
    if (dir != setting(QStringLiteral("library/gamesDir")).toString())
        setSetting(QStringLiteral("library/gamesDir"), dir.isEmpty() ? QVariant() : QVariant(dir));
}

// ---- profiles ----------------------------------------------------------------------

QString SettingsDialog::selectedProfile() const
{
    const int r = m_profiles->currentRow();
    return r >= 0 && m_profiles->item(r, 1) ? m_profiles->item(r, 1)->text() : QString();
}

void SettingsDialog::reloadProfiles()
{
    const QString keep = selectedProfile();
    const Profiles all = Profiles::loadOrEmpty();
    const ProfileState st = profileState();
    m_profiles->setRowCount(0);
    for (const Profile &p : all.list) {
        const int r = m_profiles->rowCount();
        m_profiles->insertRow(r);
        auto *name = new QTableWidgetItem(p.displayName());
        if (p.id == st.id) {
            QFont f = name->font();
            f.setBold(true);
            name->setFont(f);
            name->setIcon(QIcon::fromTheme(QStringLiteral("user-identity")));
        }
        m_profiles->setItem(r, 0, name);
        m_profiles->setItem(r, 1, new QTableWidgetItem(p.id));
        m_profiles->setItem(r, 2, new QTableWidgetItem(p.admin ? tr("yes") : QString()));
        m_profiles->setItem(r, 3, new QTableWidgetItem(p.password.isEmpty() ? QString() : tr("set")));
        if (p.id == keep)
            m_profiles->selectRow(r);
    }
    m_profiles->resizeColumnsToContents();
    m_profiles->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    if (all.isEmpty())
        m_pHere->setText(tr("No profiles: everyone shares the saves and play time. The first profile added gets "
                            "the library's current saves, play time and screenshots."));
    else if (!st.error.isEmpty())
        m_pHere->setText(st.error);
    else if (st.id.isEmpty())
        m_pHere->setText(tr("Nobody is picked on this machine yet: games will not start until someone is."));
    else {
        const Profile *p = all.find(st.id);
        const QString who = p ? p->displayName() : st.id;
        m_pHere->setText(st.source == QLatin1String("env")      ? tr("Playing here: %1 (given when trebucket started).").arg(who)
                         : st.source == QLatin1String("only")  ? tr("Playing here: %1 (the only profile).").arg(who)
                                                                : tr("Playing here: %1.").arg(who));
    }
    updateProfileButtons();
}

void SettingsDialog::updateProfileButtons()
{
    const QString id = selectedProfile();
    const Profile *p = Profiles::loadOrEmpty().find(id);
    for (QToolButton *b : {m_pRename, m_pPassword, m_pAdmin, m_pUse, m_pRemove})
        b->setEnabled(p);
    m_pAdmin->setChecked(p && p->admin);
    m_pUse->setEnabled(p && id != currentProfile());
}

bool SettingsDialog::profileResult(const QString &title, const ProfileOp &op)
{
    reloadProfiles();
    if (!op.ok) {
        QMessageBox::warning(this, title, op.error);
        return false;
    }
    if (!op.moved.errors.isEmpty() || !op.moved.warnings.isEmpty() || !op.notes.isEmpty()) {
        QMessageBox box(op.moved.errors.isEmpty() ? QMessageBox::Information : QMessageBox::Warning, title,
                        op.moved.errors.isEmpty() ? tr("Done.") : tr("Done, with errors."), QMessageBox::Ok, this);
        box.setDetailedText((op.moved.errors + op.moved.warnings + op.notes + op.moved.moved).join(QLatin1Char('\n')));
        box.setInformativeText((op.moved.errors + op.notes).join(QLatin1Char('\n')));
        box.exec();
    }
    return true;
}

void SettingsDialog::addProfileClicked()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Add profile"), tr("Name:"), QLineEdit::Normal, QString(), &ok)
                             .trimmed();
    if (!ok || name.isEmpty())
        return;
    const ProfileOp dry = addProfile(name, QString(), false, QString(), true);
    if (!dry.ok) {
        QMessageBox::warning(this, tr("Add profile"), dry.error);
        return;
    }
    if (!dry.moved.moved.isEmpty() || !dry.moved.errors.isEmpty()) {
        QMessageBox box(QMessageBox::Question, tr("Add profile"),
                        tr("%1 is the first profile: the library's saves, play time and screenshots become theirs "
                           "(%n item(s) move).", nullptr, int(dry.moved.moved.size()))
                            .arg(name),
                        QMessageBox::Cancel, this);
        box.setDetailedText((dry.moved.errors + dry.moved.warnings + dry.moved.moved).join(QLatin1Char('\n')));
        QPushButton *go = box.addButton(tr("Add"), QMessageBox::AcceptRole);
        box.setDefaultButton(go);
        box.exec();
        if (box.clickedButton() != go)
            return;
    }
    profileResult(tr("Add profile"), addProfile(name));
}

void SettingsDialog::removeProfileClicked()
{
    const QString id = selectedProfile();
    const ProfileOp dry = removeProfile(id, true);
    if (!dry.ok) {
        QMessageBox::warning(this, tr("Remove profile"), dry.error);
        return;
    }
    QMessageBox box(QMessageBox::Warning, tr("Remove profile"),
                    tr("Remove %1 from the profiles?").arg(dry.profile.displayName()), QMessageBox::Cancel, this);
    QStringList info = dry.notes;
    if (!dry.moved.moved.isEmpty())
        info << tr("They are the last profile: their saves, play time and screenshots become the library's again.");
    box.setInformativeText(info.join(QLatin1Char('\n')));
    if (!dry.moved.moved.isEmpty())
        box.setDetailedText(dry.moved.moved.join(QLatin1Char('\n')));
    QPushButton *go = box.addButton(tr("Remove"), QMessageBox::DestructiveRole);
    box.exec();
    if (box.clickedButton() != go)
        return;
    profileResult(tr("Remove profile"), removeProfile(id));
}

void SettingsDialog::passwordClicked()
{
    const QString id = selectedProfile();
    QDialog d(this);
    d.setWindowTitle(tr("Password of %1").arg(id));
    auto *f = new QFormLayout(&d);
    f->addRow(note(tr("Used when this profile plays from another machine through a trebucket server. "
                      "Leave both empty to remove the password.")));
    auto *p1 = new QLineEdit;
    auto *p2 = new QLineEdit;
    p1->setEchoMode(QLineEdit::Password);
    p2->setEchoMode(QLineEdit::Password);
    f->addRow(tr("Password:"), p1);
    f->addRow(tr("Again:"), p2);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    f->addRow(bb);
    connect(bb, &QDialogButtonBox::accepted, &d, [&] {
        if (p1->text() != p2->text())
            QMessageBox::warning(&d, d.windowTitle(), tr("The two passwords differ."));
        else
            d.accept();
    });
    connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    if (d.exec() == QDialog::Accepted)
        profileResult(d.windowTitle(), setProfilePassword(id, p1->text()));
}

void SettingsDialog::reloadLibs()
{
    const int r0 = m_libs->currentRow();
    const QString keep = r0 >= 0 && m_libs->item(r0, 0)
                             ? m_libs->item(r0, 0)->text() + QLatin1Char(' ') + m_libs->item(r0, 1)->text()
                             : QString();
    Library library;
    library.load();
    const QList<Game> games = library.loadGames();
    QStringList warnings;
    const QList<LibInfo> libs = installedLibs(&warnings);
    m_libs->setRowCount(0);
    for (const LibInfo &l : libs) {
        const int r = m_libs->rowCount();
        m_libs->insertRow(r);
        const QStringList users = libUsers(games, l.name, l.version);
        auto *name = new QTableWidgetItem(l.name);
        name->setToolTip(projectile::cleanText(l.description.toUtf8()));
        m_libs->setItem(r, 0, name);
        m_libs->setItem(r, 1, new QTableWidgetItem(l.version));
        m_libs->setItem(r, 2, new QTableWidgetItem(l.builtin ? tr("bundled") : QString()));
        auto *used = new QTableWidgetItem(users.isEmpty() ? QString() : QString::number(users.size()));
        used->setToolTip(users.join(QLatin1Char('\n')));
        used->setData(Qt::UserRole, users);
        m_libs->setItem(r, 3, used);
        if (l.name + QLatin1Char(' ') + l.version == keep)
            m_libs->selectRow(r);
    }
    m_libs->resizeColumnsToContents();
    m_libs->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_libNote->setText(libs.isEmpty() ? tr("No libraries installed.") : warnings.join(QLatin1Char('\n')));
    showLib();
}

void SettingsDialog::showLib()
{
    const int r = m_libs->currentRow();
    m_libRemove->setEnabled(false);
    m_libText->clear();
    if (r < 0 || !m_libs->item(r, 0))
        return;
    QString err;
    const auto l = findLib(m_libs->item(r, 0)->text(), m_libs->item(r, 1)->text(), &err);
    if (!l) {
        m_libText->setPlainText(err);
        return;
    }
    QStringList others;
    for (int i = 0; i < m_libs->rowCount(); ++i)
        if (i != r && m_libs->item(i, 0)->text() == l->name)
            others << m_libs->item(i, 1)->text();
    m_libText->setPlainText(libShowText(*l, m_libs->item(r, 3)->data(Qt::UserRole).toStringList(), others));
    m_libRemove->setEnabled(!l->builtin);
}

void SettingsDialog::removeLibClicked()
{
    const int r = m_libs->currentRow();
    if (r < 0 || !m_libs->item(r, 0))
        return;
    const QString name = m_libs->item(r, 0)->text(), version = m_libs->item(r, 1)->text();
    const QStringList users = m_libs->item(r, 3)->data(Qt::UserRole).toStringList();
    QMessageBox box(QMessageBox::Warning, tr("Remove library"), tr("Delete %1 %2 from the config folder?").arg(name, version),
                    QMessageBox::Cancel, this);
    if (!users.isEmpty()) {
        box.setInformativeText(tr("%n game version(s) take it. One that names this version will not start until it "
                                  "is installed again; one that takes the newest gets the newest left.",
                                  nullptr, int(users.size())));
        box.setDetailedText(users.join(QLatin1Char('\n')));
    }
    QPushButton *go = box.addButton(tr("Remove"), QMessageBox::DestructiveRole);
    box.exec();
    if (box.clickedButton() != go)
        return;
    QString err;
    if (!removeLib(name, version, &err))
        QMessageBox::warning(this, tr("Remove library"), err);
    reloadLibs();
}

void SettingsDialog::addRunnerRow(const QString &name, const QString &path)
{
    const int r = m_runners->rowCount();
    m_runners->insertRow(r);
    m_runners->setItem(r, 0, new QTableWidgetItem(name));
    m_runners->setItem(r, 1, new QTableWidgetItem(path));
}

void SettingsDialog::loadPadDefaults()
{
    QString err;
    m_padDoc = m_padLoaded = pad::loadDefaults(&err);
    m_padError->setText(err.isEmpty() ? QString() : tr("%1 cannot be read and is not overwritten unless you change it here.").arg(err));
    m_padError->setVisible(!err.isEmpty());
    m_padShown.clear();
    m_padLoading = true;
    fillPadRunners(QStringLiteral("wine"));
    m_padLoading = false;
    showPadRunner();
}

void SettingsDialog::fillPadRunners(const QString &select)
{
    QStringList names{QStringLiteral("wine"), QStringLiteral("dosbox-x"), QStringLiteral("native"), QStringLiteral("custom")};
    for (const QString &n : m_padDoc.value(QLatin1String("runners")).toObject().keys())
        if (!names.contains(n))
            names << n;
    const auto rmap = runners();
    for (auto it = rmap.cbegin(); it != rmap.cend(); ++it)
        if (!names.contains(it.key()))
            names << it.key();
    if (!select.isEmpty() && !names.contains(select))
        names << select;
    m_padRunner->clear();
    for (const QString &n : names) {
        const bool has = !pad::runnerDefault(m_padDoc, n).isEmpty()
                         || m_padDoc.value(QLatin1String("runners")).toObject().contains(n);
        m_padRunner->addItem(has ? tr("%1 (has a default)").arg(n) : n, n);
    }
    m_padRunner->addItem(tr("Other runner…"), QString());
    m_padRunner->setCurrentIndex(qMax(0, m_padRunner->findData(select)));
}

void SettingsDialog::showPadRunner()
{
    m_padShown = m_padRunner->currentData().toString();
    const QJsonObject runnersObj = m_padDoc.value(QLatin1String("runners")).toObject();
    const bool has = runnersObj.contains(m_padShown);
    m_padLoading = true;
    m_padMode->setCurrentIndex(has ? 1 : 0);
    m_padEditor->setValue(runnersObj.value(m_padShown).toObject());
    m_padEditor->setEnabled(has);
    m_padLoading = false;
}

void SettingsDialog::storePadRunner()
{
    if (m_padLoading || m_padShown.isEmpty())
        return;
    QJsonObject runnersObj = m_padDoc.value(QLatin1String("runners")).toObject();
    if (m_padMode->currentIndex() == 1)
        runnersObj.insert(m_padShown, m_padEditor->value());
    else
        runnersObj.remove(m_padShown);
    if (runnersObj.isEmpty())
        m_padDoc.remove(QStringLiteral("runners"));
    else
        m_padDoc.insert(QStringLiteral("runners"), runnersObj);
    // The "(has a default)" marks.
    const int i = m_padRunner->findData(m_padShown);
    if (i >= 0) {
        m_padLoading = true;
        m_padRunner->setItemText(i, runnersObj.contains(m_padShown) ? tr("%1 (has a default)").arg(m_padShown) : m_padShown);
        m_padLoading = false;
    }
}

void SettingsDialog::updateCodeExecution()
{
    const bool allowed = codeExecutionAllowed();
    m_codeExec->setText(allowed ? tr("Allowed") : tr("Forbidden. Only editing %1 by hand allows it again.").arg(localSettingsFile()));
    m_forbidCode->setEnabled(allowed);
    m_sessions->setEnabled(allowed);
}

void SettingsDialog::updateServeStatus()
{
    const ServeStatus st = serveStatus();
    m_srvStart->setVisible(!st.running);
    if (!st.running) {
        m_srvStatus->setText(tr("not running. These settings are used when it starts."));
        return;
    }
    QStringList parts{tr("running, pid %1").arg(st.info.value(QStringLiteral("pid")).toInteger())};
    const QJsonObject http = st.info.value(QStringLiteral("http")).toObject();
    if (!st.httpUrl().isEmpty())
        parts << st.httpUrl();
    else if (http.value(QStringLiteral("enabled")).toBool())
        parts << tr("HTTP failed: %1").arg(http.value(QStringLiteral("error")).toString());
    if (http.contains(QStringLiteral("proxyError")))
        parts << tr("no proxy trusted: %1").arg(http.value(QStringLiteral("proxyError")).toString());
    const QJsonObject ses = st.info.value(QStringLiteral("sessions")).toObject();
    if (ses.contains(QStringLiteral("error")))
        parts << tr("launches: %1").arg(ses.value(QStringLiteral("error")).toString());
    m_srvStatus->setText(parts.join(QStringLiteral("; ")));
}

void SettingsDialog::updateKey()
{
    const QString k = serveKey();
    m_key->setText(k);
    m_genKey->setText(k.isEmpty() ? tr("Generate") : tr("Regenerate"));
    m_copyKey->setEnabled(!k.isEmpty());
    m_copyCmd->setEnabled(!k.isEmpty());
    m_showKey->setEnabled(!k.isEmpty());
}

void SettingsDialog::accept()
{
    const QString wr = m_workRoot->text().trimmed();
    if (!wr.isEmpty()) {
        const QString abs = expandTilde(wr);
        if (!QFileInfo(abs).isAbsolute()) {
            QMessageBox::warning(this, tr("Settings"), tr("The work root must be an absolute path."));
            return;
        }
        QString err;
        if (!mkpath(abs, &err)) {
            QMessageBox::warning(this, tr("Settings"), err);
            return;
        }
    }

    static const QRegularExpression nameRe(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._+-]*$"));
    QMap<QString, QString> wanted;
    for (int r = 0; r < m_runners->rowCount(); ++r) {
        const QString name = m_runners->item(r, 0)->text().trimmed();
        const QString path = m_runners->item(r, 1)->text().trimmed();
        if (name.isEmpty() && path.isEmpty())
            continue;
        if (!nameRe.match(name).hasMatch()) {
            QMessageBox::warning(this, tr("Settings"),
                                 tr("Runner names are letters, digits and . _ + - (row %1).").arg(r + 1));
            return;
        }
        if (wanted.contains(name)) {
            QMessageBox::warning(this, tr("Settings"), tr("Runner %1 is listed twice.").arg(name));
            return;
        }
        if (path.isEmpty() || !QFileInfo(expandTilde(path)).isAbsolute()) {
            QMessageBox::warning(this, tr("Settings"), tr("Runner %1 needs an absolute path.").arg(name));
            return;
        }
        wanted.insert(name, QDir::cleanPath(expandTilde(path)));
    }

    const QString listen = m_listen->text().trimmed();
    if (!listen.isEmpty()) {
        QHostAddress addr;
        quint16 port = 0;
        QString err;
        if (!parseListen(listen, &addr, &port, &err)) {
            QMessageBox::warning(this, tr("Settings"), err);
            return;
        }
    }
    QStringList proxies;
    for (const QString &p : m_proxies->text().split(QRegularExpression(QStringLiteral("[,\\s]+")), Qt::SkipEmptyParts))
        proxies << p;
    {
        QString err;
        if (!parseTrustedProxies(proxies, nullptr, &err)) {
            QMessageBox::warning(this, tr("Settings"), err);
            return;
        }
    }
    if (m_srvAutostart->isChecked() != serveAutostart()) {
        QString err;
        if (!setServeAutostart(m_srvAutostart->isChecked(), &err)) {
            QMessageBox::warning(this, tr("Settings"), err);
            return;
        }
    }

    setSetting(QStringLiteral("archive/workRoot"), wr.isEmpty() ? QVariant() : QVariant(wr));
    if (m_buildExpiry->currentData().toInt() != buildExpiryDays())
        setBuildExpiryDays(m_buildExpiry->currentData().toInt());
    setSetting(QStringLiteral("logs/keep"), m_logs->value());
    setSetting(QStringLiteral("gui/tray"), m_tray->isChecked());
    setSetting(QStringLiteral("network/blockGames"), m_blockNetwork->isChecked() ? QVariant(true) : QVariant());
    setSetting(QStringLiteral("network/allowGameOverride"), m_gameNetworkOverride->isChecked() ? QVariant(true) : QVariant());
    const auto old = runners();
    for (auto it = old.cbegin(); it != old.cend(); ++it)
        if (!wanted.contains(it.key()))
            setRunner(it.key(), QString());
    for (auto it = wanted.cbegin(); it != wanted.cend(); ++it)
        if (old.value(it.key()) != it.value())
            setRunner(it.key(), it.value());
    if (m_padDoc != m_padLoaded) {
        QString err;
        if (!pad::saveDefaults(m_padDoc, &err))
            QMessageBox::warning(this, tr("Settings"), err);
        else
            m_padLoaded = m_padDoc;
    }
    const ServeSettings srv = serveSettings();
    if (srv.http != m_serve->isChecked())
        setServeSetting(QStringLiteral("http"), m_serve->isChecked());
    if (srv.listen != (listen.isEmpty() ? defaultServeListen() : listen))
        setServeSetting(QStringLiteral("listen"), listen.isEmpty() ? QVariant() : QVariant(listen));
    if (srv.trustedProxies != proxies)
        setServeSetting(QStringLiteral("trustedProxies"), proxies.isEmpty() ? QVariant() : QVariant(proxies.join(QLatin1Char(','))));
    if (srv.sessions != m_sessions->isChecked())
        setServeSetting(QStringLiteral("sessions"), m_sessions->isChecked() ? QVariant() : QVariant(false));
    if (srv.tokenDays != m_tokenDays->value())
        setServeSetting(QStringLiteral("tokenDays"), m_tokenDays->value() ? QVariant(m_tokenDays->value()) : QVariant());
    saveGamesDir();
    if (m_relative->isChecked() != relativeLibraryPaths()) {
        setSetting(QStringLiteral("library/relativePaths"), m_relative->isChecked() ? QVariant(true) : QVariant());
        QString err;
        if (QFileInfo::exists(Library::path()) && !Library::modify([](QStringList &) { return true; }, &err))
            QMessageBox::warning(this, tr("Settings"), err);
    }
    QDialog::accept();
}

} // namespace tb
