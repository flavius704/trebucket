// SPDX-License-Identifier: EUPL-1.2
#include "mainwindow.h"

#include "detailspane.h"
#include "editdialog.h"
#include "gamemodel.h"
#include "projectiledialog.h"
#include "remotedialog.h"
#include "screenshotgallery.h"
#include "shared/sessionmanager.h"
#include "shared/audiooutputs.h"
#include "shared/frontbridge.h"
#include "shared/gamekeys.h"
#include "shared/power.h"
#include "shared/volume.h"
#include "settingsdialog.h"
#include "whoplaysdialog.h"

#include "serve/serve.h"
#include "core/build.h"
#include "core/discs.h"
#include "core/game.h"
#include "core/launchspec.h"
#include "core/library.h"
#include "core/localcopy.h"
#include "shared/syncrunner.h"
#include "core/process.h"
#include "core/profiles.h"
#include "core/remote.h"
#include "core/settings.h"
#include "core/supervisor.h"
#include "core/util.h"
#include "core/wineprefix.h"
#include "shared/remotejob.h"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include "openexternal.h"
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QSocketNotifier>
#include <QSplitter>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTableView>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>
#include <utility>

#include <sys/inotify.h>

namespace tb {

namespace {

const QString kConfigWatch = QString();
const QString kSessionsWatch = QStringLiteral("\x01");
const QString kLocalWatch = QStringLiteral("\x02");

// Columns hidden until the user shows them.
const QStringList kHiddenByDefault{QStringLiteral("publisher"), QStringLiteral("platform"), QStringLiteral("source"),
                                   QStringLiteral("versions"), QStringLiteral("id"), QStringLiteral("folder")};

QSettings guiSettings() { return QSettings(settingsFile(), QSettings::IniFormat); }

QString versionRef(const QString &folder, const QString &version)
{
    return version.isEmpty() ? folder : folder + QLatin1Char(':') + version;
}

QString countText(const QJsonObject &o, const char *key)
{
    return QString::number(o.value(QLatin1String(key)).toInt());
}

} // namespace

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("trebucket"));
    resize(1200, 720);

    m_model = new GameModel(this);
    m_proxy = new GameFilterProxy(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setSortRole(GameModel::SortRole);
    m_proxy->setSortCaseSensitivity(Qt::CaseInsensitive);

    m_view = new QTableView;
    m_view->setModel(m_proxy);
    m_view->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_view->setSelectionMode(QAbstractItemView::SingleSelection);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setSortingEnabled(true);
    m_view->setAlternatingRowColors(true);
    m_view->setWordWrap(false);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->verticalHeader()->hide();
    m_view->verticalHeader()->setDefaultSectionSize(m_view->fontMetrics().height() + 8);
    m_view->horizontalHeader()->setSectionsMovable(true);
    m_view->horizontalHeader()->setHighlightSections(false);
    m_view->horizontalHeader()->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->horizontalHeader()->setStretchLastSection(true);

    m_details = new DetailsPane;
    m_splitter = new QSplitter;
    m_splitter->addWidget(m_view);
    m_splitter->addWidget(m_details);
    m_splitter->setStretchFactor(0, 3);
    m_splitter->setStretchFactor(1, 1);
    setCentralWidget(m_splitter);

    // Toolbar
    QToolBar *tb = addToolBar(tr("Main"));
    tb->setObjectName(QStringLiteral("main"));
    tb->setMovable(false);
    tb->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    QAction *playA = tb->addAction(QIcon::fromTheme(QStringLiteral("media-playback-start")), tr("Play"), this, &MainWindow::playSelected);
    playA->setToolTip(tr("Start the default version (Enter)"));
    tb->addSeparator();
    tb->addAction(QIcon::fromTheme(QStringLiteral("list-add")), tr("Add…"), this, &MainWindow::addGame)
        ->setToolTip(tr("Add a folder that has a trebucket.json"));
    tb->addAction(QIcon::fromTheme(QStringLiteral("document-new")), tr("New…"), this, &MainWindow::newGame)
        ->setToolTip(tr("Create trebucket.json for a game folder"));
    tb->addAction(QIcon::fromTheme(QStringLiteral("network-server")), tr("From server…"), this, &MainWindow::browseRemote)
        ->setToolTip(tr("Add games from another machine's trebucket server (Settings → Remote)"));
    tb->addAction(QIcon::fromTheme(QStringLiteral("package-x-generic")), tr("Projectile…"), this, &MainWindow::applyProjectile)
        ->setToolTip(tr("Build a game folder from a projectile"));
    QAction *editA = tb->addAction(QIcon::fromTheme(QStringLiteral("document-edit")), tr("Edit…"), this,
                                   [this] { editGame(currentFolder()); });
    editA->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_E));
    tb->addAction(QIcon::fromTheme(QStringLiteral("list-remove")), tr("Remove"), this,
                                     [this] { removeGame(currentFolder()); });
    tb->addSeparator();
    tb->addAction(QIcon::fromTheme(QStringLiteral("configure")), tr("Settings…"), this, [this] { openSettings(); });
    auto *spacer = new QWidget;
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    tb->addWidget(spacer);
    // Who plays on this machine: shown once profiles.json lists anyone.
    m_profile = new QComboBox;
    m_profile->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_profile->setToolTip(tr("Who is playing on this machine: their saves, play time and screenshots"));
    m_profileAction = tb->addWidget(m_profile);
    connect(m_profile, &QComboBox::activated, this, [this] { switchProfile(m_profile->currentData().toString()); });
    m_quick = new QComboBox;
    m_quick->addItem(tr("All games"), GameFilterProxy::All);
    m_quick->addItem(tr("Favourites"), GameFilterProxy::Favourites);
    m_quick->addItem(tr("Running"), GameFilterProxy::Running);
    m_quick->addItem(tr("Never played"), GameFilterProxy::NeverPlayed);
    m_quick->addItem(tr("Missing / invalid"), GameFilterProxy::Missing);
    m_quick->addItem(tr("Wine"), GameFilterProxy::Wine);
    m_quick->addItem(tr("Archive mode"), GameFilterProxy::Archive);
    tb->addWidget(m_quick);
    m_filter = new QLineEdit;
    m_filter->setPlaceholderText(tr("Filter (Ctrl+F)"));
    m_filter->setClearButtonEnabled(true);
    m_filter->setMaximumWidth(280);
    tb->addWidget(m_filter);
    new QShortcut(QKeySequence::Find, this, [this] {
        m_filter->setFocus();
        m_filter->selectAll();
    });
    connect(m_filter, &QLineEdit::textChanged, m_proxy, &GameFilterProxy::setText);
    connect(m_quick, &QComboBox::currentIndexChanged, this,
            [this] { m_proxy->setQuick(GameFilterProxy::Quick(m_quick->currentData().toInt())); });
    // Enter in the filter starts the only (or first) match.
    connect(m_filter, &QLineEdit::returnPressed, this, [this] {
        if (m_proxy->rowCount() > 0) {
            m_view->setCurrentIndex(m_proxy->index(0, 0));
            m_view->setFocus();
        }
    });

    auto *playKey = new QShortcut(QKeySequence(Qt::Key_Return), m_view, [this] { playSelected(); });
    playKey->setContext(Qt::WidgetShortcut);
    auto *playKey2 = new QShortcut(QKeySequence(Qt::Key_Enter), m_view, [this] { playSelected(); });
    playKey2->setContext(Qt::WidgetShortcut);
    auto *delKey = new QShortcut(QKeySequence::Delete, m_view, [this] { removeGame(currentFolder()); });
    delKey->setContext(Qt::WidgetShortcut);
    connect(m_view, &QTableView::doubleClicked, this, [this] { playSelected(); });
    connect(m_view, &QTableView::customContextMenuRequested, this, &MainWindow::showContextMenu);
    connect(m_view->horizontalHeader(), &QHeaderView::customContextMenuRequested, this, &MainWindow::showHeaderMenu);
    connect(m_view->selectionModel(), &QItemSelectionModel::currentRowChanged, this, &MainWindow::updateDetails);
    connect(m_details, &DetailsPane::playRequested, this, [this](const QString &f, const QString &v) { play(f, v); });
    connect(m_details, &DetailsPane::editRequested, this, &MainWindow::editGame);
    connect(m_details, &DetailsPane::screenshotsRequested, this, &MainWindow::openScreenshots);

    // A model reset (reload, custom columns appearing) drops the header
    // state and the selection: keep both by key.
    connect(m_model, &QAbstractItemModel::modelAboutToBeReset, this, [this] {
        m_selectedBeforeReset = currentFolder();
        if (m_layoutRestored)
            saveLayout();
    });
    connect(m_model, &QAbstractItemModel::modelReset, this, [this] {
        restoreLayout();
        const int r = m_model->rowOf(m_selectedBeforeReset);
        if (r >= 0)
            m_view->setCurrentIndex(m_proxy->mapFromSource(m_model->index(r, 0)));
        updateDetails();
    });
    connect(m_model, &QAbstractItemModel::dataChanged, this, [this](const QModelIndex &tl) {
        if (tl.row() == m_model->rowOf(currentFolder()))
            updateDetails();
    });

    // Sessions
    m_sessions = new SessionManager(this);
    QString err;
    // `trebucket serve` taking the CLI's launches is as it should be.
    if (!m_sessions->listen(&err) && !serveStatus().running)
        statusBar()->showMessage(tr("Launch requests from the command line are not handled by this window: %1").arg(err), 15000);
    connect(m_sessions, &SessionManager::sessionsChanged, this, &MainWindow::updateSessions);
    connect(m_sessions, &SessionManager::sessionEnded, this, &MainWindow::onSessionEnded);
    connect(m_sessions, &SessionManager::sessionEvent, this, &MainWindow::onSessionEvent);
    startBridge();
    connect(m_sessions, &SessionManager::discChanged, this, [this](const QString &folder, bool ok, const QString &msg) {
        const Game *g = m_model->gameAt(m_model->rowOf(folder));
        const QString name = g ? g->title() : folder;
        if (ok)
            statusBar()->showMessage(QStringLiteral("%1: %2").arg(name, msg), 10000);
        else
            QMessageBox::warning(this, tr("Change disc"), QStringLiteral("%1: %2").arg(name, msg));
    });

    m_runningBar = new QWidget;
    auto *rl = new QHBoxLayout(m_runningBar);
    rl->setContentsMargins(0, 0, 0, 0);
    statusBar()->addPermanentWidget(m_runningBar);
    m_offlineLabel = new QLabel;
    m_offlineLabel->setVisible(false);
    statusBar()->addPermanentWidget(m_offlineLabel);
    m_conflictsButton = new QToolButton;
    m_conflictsButton->setAutoRaise(true);
    m_conflictsButton->setIcon(QIcon::fromTheme(QStringLiteral("dialog-warning")));
    m_conflictsButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_conflictsButton->setToolTip(tr("Files changed both here and on the share since the last sync: pick which version to keep"));
    m_conflictsButton->setVisible(false);
    connect(m_conflictsButton, &QToolButton::clicked, this, &MainWindow::showConflicts);
    statusBar()->addPermanentWidget(m_conflictsButton);

    // File watching
    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(200);
    connect(m_debounce, &QTimer::timeout, this, &MainWindow::flushChanges);
    if (m_inotify.isValid()) {
        m_notifier = new QSocketNotifier(m_inotify.fd(), QSocketNotifier::Read, this);
        connect(m_notifier, &QSocketNotifier::activated, this, &MainWindow::onInotify);
    }

    {
        QSettings s = guiSettings();
        restoreGeometry(s.value(QStringLiteral("gui/geometry")).toByteArray());
        m_splitter->restoreState(s.value(QStringLiteral("gui/splitter")).toByteArray());
        m_quick->setCurrentIndex(qMax(0, m_quick->findData(s.value(QStringLiteral("gui/quickFilter"), 0).toInt())));
    }

    m_configDir = configDir();
    refreshProfiles();
    m_model->reload();
    m_layoutRestored = true;
    if (m_proxy->rowCount() > 0 && !m_view->currentIndex().isValid())
        m_view->setCurrentIndex(m_proxy->index(0, 0));
    rewatch();
    m_sessions->refresh();
    updateSessions();
    setupTray();
    SessionManager::pruneKeptBuilds();

    m_sync = new SyncRunner(this);
    connect(m_sync, &SyncRunner::finished, this, &MainWindow::syncFinished);
    connect(m_sync, &SyncRunner::remoteFinished, this, [this](bool pending) {
        if (!pending)
            statusBar()->showMessage(tr("What waited for the server was sent."), 8000);
    });
    updateOfflineState();
    m_sync->start();

    if (m_model->rowCount() == 0)
        statusBar()->showMessage(tr("The library is empty. Add a game folder with Add… or New…, or with `trebucket add <folder>`."));
}

MainWindow::~MainWindow() = default;

void MainWindow::closeEvent(QCloseEvent *e)
{
    if (m_tray && m_tray->isVisible() && !m_quitting) {
        hide();
        e->ignore();
        return;
    }
    for (const QPointer<EditDialog> &d : std::as_const(m_editors))
        if (d && d->isVisible()) {
            d->raise();
            if (QMessageBox::question(this, tr("Quit"), tr("An edit dialog is still open. Quit and discard its changes?"))
                != QMessageBox::Yes) {
                e->ignore();
                m_quitting = false;
                return;
            }
            break;
        }
    saveWindowState();
    e->accept();
    qApp->quit();
}

void MainWindow::saveWindowState()
{
    saveLayout();
    QSettings s = guiSettings();
    s.setValue(QStringLiteral("gui/geometry"), saveGeometry());
    s.setValue(QStringLiteral("gui/splitter"), m_splitter->saveState());
    s.setValue(QStringLiteral("gui/quickFilter"), m_quick->currentData().toInt());
}

void MainWindow::shutdown()
{
    saveWindowState();
    qApp->quit();
}

// ---- selection -----------------------------------------------------------------

QString MainWindow::currentFolder() const
{
    const QModelIndex i = m_view->currentIndex();
    return i.isValid() ? i.data(GameModel::FolderRole).toString() : QString();
}

const Game *MainWindow::currentGame() const { return m_model->gameAt(m_model->rowOf(currentFolder())); }

void MainWindow::updateDetails()
{
    const Game *g = currentGame();
    if (g)
        m_details->setGame(g, m_model->isBusy(g->folder));
    else
        m_details->clear();
}

// ---- actions --------------------------------------------------------------------

bool MainWindow::stopSession(const QString &folder, QString *err)
{
    if (const auto s = m_sessions->sessionFor(folder); s && s->quitKeys && isActiveWindow())
        showMinimized();
    return m_sessions->stop(folder, err);
}

void MainWindow::play(const QString &folder, const QString &version)
{
    if (folder.isEmpty())
        return;
    if (const ProfileState ps = profileState(); ps.needsPick() || !ps.error.isEmpty()) {
        QMessageBox::information(this, tr("Play"),
                                 ps.error.isEmpty() ? tr("Pick who is playing first (the list in the toolbar).") : ps.error);
        m_profile->setFocus();
        m_profile->showPopup();
        return;
    }
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    if (g && (g->missing || !g->loadError.isEmpty())) {
        QMessageBox::warning(this, tr("Play"), g->missing ? tr("%1 is missing.").arg(folder) : g->loadError);
        return;
    }
    if (const auto s = m_sessions->sessionFor(folder)) {
        statusBar()->showMessage(tr("%1 is already running (version %2).").arg(s->title, s->version), 8000);
        return;
    }
    if (g) {
        const QString vid = version.isEmpty() ? g->defaultVersionId() : version;
        for (const Version &v : g->versions())
            if (v.id == vid) {
                const QString problem = runnerProblem(v);
                if (!problem.isEmpty()) {
                    QMessageBox::warning(this, tr("Play"), tr("%1 (%2) cannot start here: %3")
                                                               .arg(g->title(), v.displayName(), problem));
                    return;
                }
                if (const QStringList missing = missingSourcesForLaunch(*g, v); !missing.isEmpty()) {
                    QMessageBox box(QMessageBox::Warning, tr("Play"),
                                    tr("%n source(s) of %1 (%2) cannot be found. The build kept from the last "
                                       "launch can still be started as it is; it is brought up to date once "
                                       "they are back.", nullptr, int(missing.size()))
                                        .arg(g->title(), v.displayName()),
                                    QMessageBox::Cancel, this);
                    box.setInformativeText(missing.join(QLatin1Char('\n')));
                    QPushButton *go = box.addButton(tr("Launch"), QMessageBox::AcceptRole);
                    box.setDefaultButton(go);
                    box.exec();
                    if (box.clickedButton() != go)
                        return;
                    // The box ran the event loop: the model may have reloaded.
                    g = m_model->gameAt(m_model->rowOf(folder));
                }
                break;
            }
    }
    // Asked before anything is fetched: a split game needs its players.
    m_players.remove(folder);
    if (g && profileState().enabled)
        if (const Multiplayer m = multiplayerOf(g->doc, version.isEmpty() ? g->defaultVersionId() : version); m.split()) {
            const std::optional<QStringList> who = askWhoPlays(this, g->title(), m);
            if (!who)
                return;
            m_players.insert(folder, *who);
            // The dialog ran the event loop: the game may be gone by now.
            g = m_model->gameAt(m_model->rowOf(folder));
        }
    if (g && isRemoteMirror(folder)) {
        checkRemoteThenStart(folder, version.isEmpty() ? g->defaultVersionId() : version);
        return;
    }
    startSession(folder, version, false);
}

void MainWindow::startSession(const QString &folder, const QString &version, bool update)
{
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    QString err;
    const QStringList players = m_players.take(folder);
    if (!m_sessions->launch(folder, version, &err, nullptr, QString(), update, players)) {
        QMessageBox::warning(this, tr("Play"), err);
        return;
    }
    statusBar()->showMessage(tr("Starting %1…").arg(g ? g->title() : folder), 5000);
    updateSessions();
}

void MainWindow::startBridge()
{
    m_gameKeys = new GameKeys(this);
    connect(m_sessions, &SessionManager::sessionsChanged, m_gameKeys, [this] { m_gameKeys->setSessions(m_sessions->sessions()); });
    // What is starting, for Home Assistant's progress.
    connect(m_sessions, &SessionManager::sessionEvent, this, [this](const QString &folder, const QJsonObject &ev) {
        const QString kind = ev.value(QLatin1String("event")).toString();
        if (kind == QLatin1String("status") || kind == QLatin1String("progress")) {
            if (m_bridgeStarting.value(QLatin1String("folder")).toString() != folder) {
                const Game *g = m_model->gameAt(m_model->rowOf(folder));
                m_bridgeStarting = {{QStringLiteral("folder"), folder},
                                    {QStringLiteral("title"), g ? g->title() : QFileInfo(folder).fileName()},
                                    {QStringLiteral("status"), QString()},
                                    {QStringLiteral("progress"), -1}};
            }
            if (kind == QLatin1String("status")) {
                m_bridgeStarting.insert(QStringLiteral("status"), ev.value(QLatin1String("message")).toString());
                m_bridgeStarting.insert(QStringLiteral("progress"), -1);
            } else {
                const double total = ev.value(QLatin1String("total")).toDouble();
                m_bridgeStarting.insert(QStringLiteral("progress"),
                                        total > 0 ? ev.value(QLatin1String("done")).toDouble() / total : -1);
            }
        } else if ((kind == QLatin1String("running") || kind == QLatin1String("ended"))
                   && m_bridgeStarting.value(QLatin1String("folder")).toString() == folder) {
            m_bridgeStarting = QJsonObject();
        }
    });
    auto *volume = new Volume(this);
    auto *audio = new AudioOutputs(this);
    connect(audio, &AudioOutputs::changed, volume, &Volume::refresh);
    auto *power = new Power(this);

    FrontBridge::Parts parts;
    parts.kind = QStringLiteral("window");
    parts.sessions = m_sessions;
    parts.volume = volume;
    parts.audio = audio;
    parts.power = power;
    parts.gameKeys = m_gameKeys;
    parts.launch = [this](const QString &folder, const QString &version, const QString &profile, bool update) {
        return launchFromBridge(folder, version, profile, update);
    };
    parts.stop = [this](const QString &folder) {
        QString err;
        return stopSession(folder, &err) ? QString() : err;
    };
    parts.profile = [] { return profileState().id; };
    parts.pickProfile = [this](const QString &id) {
        if (!m_sessions->sessions().isEmpty())
            return tr("a game is running: stop it first");
        switchProfile(id);
        return QString();
    };
    // Buttons are typed to whatever has the focus (no uiKey).
    parts.uiInFront = [this] { return m_sessions->sessions().isEmpty() || isActiveWindow(); };
    parts.starting = [this] { return m_bridgeStarting; };
    m_bridge = new FrontBridge(std::move(parts), this);
    QString err;
    if (!m_bridge->listen(&err)) {
        qWarning("trebucket: no requests from trebucket serve here: %s", qPrintable(err));
        return;
    }
    volume->refresh();
    audio->start();
    power->query();
}

QString MainWindow::launchFromBridge(const QString &folder, const QString &version, const QString &profile, bool update)
{
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    if (!g)
        return tr("%1 is not in the library").arg(folder);
    if (g->missing || !g->loadError.isEmpty())
        return g->missing ? tr("%1 is missing.").arg(folder) : g->loadError;
    if (const auto s = m_sessions->sessionFor(folder))
        return tr("%1 is already running").arg(s->title);
    if (profile.isEmpty())
        if (const ProfileState ps = profileState(); ps.needsPick() || !ps.error.isEmpty())
            return ps.error.isEmpty() ? tr("nobody is picked to play here: give a profile") : ps.error;
    QString err;
    if (!m_sessions->launch(folder, version, &err, nullptr, profile, update))
        return err;
    statusBar()->showMessage(tr("Starting %1…").arg(g->title()), 5000);
    m_bridgeStarting = {{QStringLiteral("folder"), folder},
                        {QStringLiteral("title"), g->title()},
                        {QStringLiteral("status"), QString()},
                        {QStringLiteral("progress"), -1}};
    updateSessions();
    return QString();
}

void MainWindow::checkRemoteThenStart(const QString &folder, const QString &version)
{
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    if (!g || m_remoteChecks.contains(folder))
        return;
    m_remoteChecks.insert(folder);
    const QString title = g->title();
    statusBar()->showMessage(tr("%1: asking the server for changes…").arg(title));
    // Not answering in time is no reason not to play: the session says so.
    runRemoteJob(this, {QStringLiteral("update"), g->id() + QLatin1Char(':') + version, QStringLiteral("--check")}, {},
                 15000, [this, folder, version, title](const RemoteJobResult &r) {
                     m_remoteChecks.remove(folder);
                     const QJsonObject o = r.out.toObject();
                     if (!r.ok || !o.value(QLatin1String("updateAvailable")).toBool()) {
                         startSession(folder, version, false);
                         return;
                     }
                     const qint64 bytes = o.value(QLatin1String("bytes")).toInteger();
                     const int files = o.value(QLatin1String("files")).toInt();
                     QMessageBox box(QMessageBox::Question, tr("Play"), tr("An update of %1 is available.").arg(title),
                                     QMessageBox::Cancel, this);
                     box.setInformativeText(
                         (files > 0 ? tr("%n file(s) to download, %1.", nullptr, files)
                                          .arg(QLocale().formattedDataSize(bytes))
                                    : tr("Files were removed on the server."))
                         + QLatin1Char(' ') + tr("Updating rebuilds the game first; the saves stay."));
                     QPushButton *upd = box.addButton(tr("Update and play"), QMessageBox::AcceptRole);
                     QPushButton *as = box.addButton(tr("Play this one"), QMessageBox::AcceptRole);
                     box.setDefaultButton(upd);
                     box.exec();
                     if (box.clickedButton() == upd)
                         startSession(folder, version, true);
                     else if (box.clickedButton() == as)
                         startSession(folder, version, false);
                     else
                         statusBar()->clearMessage();
                 });
}

void MainWindow::browseRemote()
{
    auto *d = new RemoteLibraryDialog(this);
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d, &RemoteLibraryDialog::added, this, [this](const QString &folder) {
        m_model->reload();
        rewatch();
        const int r = m_model->rowOf(folder);
        if (r >= 0)
            m_view->setCurrentIndex(m_proxy->mapFromSource(m_model->index(r, 0)));
    });
    connect(d, &RemoteLibraryDialog::settingsWanted, this, [this] { QTimer::singleShot(0, this, [this] { openSettings(true); }); });
    d->show();
}

void MainWindow::applyProjectile()
{
    const QString file = QFileDialog::getOpenFileName(this, tr("Apply projectile"), QDir::homePath(),
                                                      tr("Projectiles (*.projectile *.zip);;All files (*)"));
    if (file.isEmpty())
        return;
    auto *d = new ProjectileDialog(file, this);
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d, &ProjectileDialog::gameAdded, this, [this] {
        m_model->reload();
        rewatch();
    });
    d->open();
}

void MainWindow::playSelected() { play(currentFolder()); }

void MainWindow::addGame()
{
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Add game folder"), QDir::homePath());
    if (dir.isEmpty())
        return;
    if (!QFileInfo::exists(dir + QLatin1Char('/') + QLatin1String(kGameFile))) {
        if (QMessageBox::question(this, tr("Add game"),
                                  tr("%1 has no trebucket.json. Create one now?").arg(dir))
            == QMessageBox::Yes) {
            auto *d = new EditDialog(dir, true, this);
            d->setAttribute(Qt::WA_DeleteOnClose);
            connect(d, &QDialog::accepted, this, [this, dir] {
                m_model->reload();
                rewatch();
                const int r = m_model->rowOf(canonicalFolder(dir));
                if (r >= 0)
                    m_view->setCurrentIndex(m_proxy->mapFromSource(m_model->index(r, 0)));
            });
            d->show();
        }
        return;
    }
    runTool(tr("Add game"), {QStringLiteral("add"), dir}, [this, dir](const QJsonObject &o) {
        m_model->reload();
        rewatch();
        const int r = m_model->rowOf(o.value(QLatin1String("folder")).toString());
        if (r >= 0)
            m_view->setCurrentIndex(m_proxy->mapFromSource(m_model->index(r, 0)));
        QString warn;
        for (const QJsonValue &i : o.value(QLatin1String("issues")).toArray())
            warn += QStringLiteral("\n• ") + i.toObject().value(QLatin1String("message")).toString();
        if (!o.value(QLatin1String("added")).toBool())
            return tr("%1 is already in the library.").arg(dir);
        return warn.isEmpty() ? QString() : tr("Added. Problems found:%1").arg(warn);
    });
}

void MainWindow::newGame()
{
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Game folder"), QDir::homePath());
    if (dir.isEmpty())
        return;
    if (QFileInfo::exists(dir + QLatin1Char('/') + QLatin1String(kGameFile))) {
        QMessageBox::information(this, tr("New game"), tr("%1 already has a trebucket.json: use Add instead.").arg(dir));
        return;
    }
    auto *d = new EditDialog(dir, true, this);
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d, &QDialog::accepted, this, [this, dir] {
        m_model->reload();
        rewatch();
        const int r = m_model->rowOf(canonicalFolder(dir));
        if (r >= 0)
            m_view->setCurrentIndex(m_proxy->mapFromSource(m_model->index(r, 0)));
    });
    d->show();
}

void MainWindow::editGame(const QString &folder)
{
    if (folder.isEmpty())
        return;
    if (QPointer<EditDialog> d = m_editors.value(folder); d) {
        d->raise();
        d->activateWindow();
        return;
    }
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    if (g && g->missing) {
        QMessageBox::warning(this, tr("Edit"), tr("%1 is missing.").arg(folder));
        return;
    }
    auto *d = new EditDialog(folder, false, this);
    d->setAttribute(Qt::WA_DeleteOnClose);
    m_editors.insert(folder, d);
    connect(d, &QDialog::accepted, this, [this, folder] { m_model->reloadGame(folder); });
    connect(d, &QObject::destroyed, this, [this, folder] { m_editors.remove(folder); });
    d->show();
}

void MainWindow::removeGame(const QString &folder)
{
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    if (!g)
        return;
    if (isRemoteMirror(folder)) {
        QMessageBox box(QMessageBox::Question, tr("Remove"),
                        tr("Remove \"%1\" (from the server) from this machine?").arg(g->title()), QMessageBox::Cancel,
                        this);
        QString info = tr("It can be added again from the server. Its folder here holds the downloaded files and "
                          "this machine's saves; the saves already sent stay on the server.");
        if (!QDir(QFileInfo(remotePendingFile(folder, QString())).absolutePath())
                 .entryList({QStringLiteral("*.json")}, QDir::Files)
                 .isEmpty())
            info += QStringLiteral("\n\n") + tr("Some saves or play time were not sent to the server yet: deleting the "
                                                 "files loses them.");
        box.setInformativeText(info);
        QPushButton *keep = box.addButton(tr("Remove"), QMessageBox::AcceptRole);
        QPushButton *del = box.addButton(tr("Remove and delete its files"), QMessageBox::DestructiveRole);
        box.setDefaultButton(keep);
        box.exec();
        if (box.clickedButton() != keep && box.clickedButton() != del)
            return;
        QStringList args{QStringLiteral("remote"), QStringLiteral("remove"), folder};
        if (box.clickedButton() == del)
            args << QStringLiteral("--delete") << QStringLiteral("--yes");
        runTool(tr("Remove"), args, [this](const QJsonObject &) {
            m_model->reload();
            rewatch();
            return QString();
        });
        return;
    }
    if (QMessageBox::question(this, tr("Remove"),
                              tr("Remove \"%1\" from the library?\n\nNo file is deleted; the folder can be added again.").arg(g->title()))
        != QMessageBox::Yes)
        return;
    runTool(tr("Remove"), {QStringLiteral("remove"), folder}, [this](const QJsonObject &) {
        m_model->reload();
        rewatch();
        return QString();
    });
}

void MainWindow::openSettings(bool remoteTab)
{
    SettingsDialog d([this] { saveWindowState(); }, [this] { applyConfigDir(); }, this);
    if (remoteTab)
        d.showRemoteTab();
    if (d.exec() == QDialog::Accepted) {
        setupTray();
        m_model->recheckRunners();
        updateDetails();
    }
}

void MainWindow::applyConfigDir()
{
    m_configDir = configDir();
    // The layout comes from the new folder: don't save the old one into it.
    m_layoutRestored = false;
    {
        QSettings s = guiSettings();
        if (s.contains(QStringLiteral("gui/splitter")))
            m_splitter->restoreState(s.value(QStringLiteral("gui/splitter")).toByteArray());
        m_quick->setCurrentIndex(qMax(0, m_quick->findData(s.value(QStringLiteral("gui/quickFilter"), 0).toInt())));
    }
    refreshProfiles();
    m_model->reload();
    m_layoutRestored = true;
    m_proxy->refilter();
    rewatch();
    setupTray();
    updateOfflineState();
    m_sync->run();
    statusBar()->showMessage(tr("Config folder: %1").arg(m_configDir), 8000);
}

void MainWindow::openPath(const QString &path)
{
    if (!QFileInfo::exists(path)) {
        QMessageBox::information(this, tr("Open"), tr("%1 does not exist (yet).").arg(path));
        return;
    }
    openExternal(QUrl::fromLocalFile(path));
}

void MainWindow::openScreenshots(const QString &folder, const QString &path)
{
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    if (!g)
        return;
    QPointer<ScreenshotGallery> d = m_galleries.value(folder);
    if (!d) {
        d = new ScreenshotGallery(g->title(), g->screenshotsDir(), this);
        d->setAttribute(Qt::WA_DeleteOnClose);
        m_galleries.insert(folder, d);
        connect(d, &QObject::destroyed, this, [this, folder] { m_galleries.remove(folder); });
    }
    if (path.isEmpty())
        d->showGrid();
    else
        d->showImage(path);
    d->show();
    d->raise();
    d->activateWindow();
}

void MainWindow::showContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_view->indexAt(pos);
    if (!idx.isValid())
        return;
    m_view->setCurrentIndex(idx);
    const Game *g = currentGame();
    if (!g)
        return;
    const QString folder = g->folder;
    const bool busy = m_model->isBusy(folder);
    const bool broken = g->missing || !g->loadError.isEmpty();
    const QList<Version> versions = broken ? QList<Version>() : g->versions();

    QMenu m(this);
    QAction *a = m.addAction(QIcon::fromTheme(QStringLiteral("media-playback-start")), tr("Play"), this, [this, folder] { play(folder); });
    a->setEnabled(!busy && !broken);
    if (busy) {
        m.addAction(QIcon::fromTheme(QStringLiteral("media-playback-stop")), tr("Stop"), this, [this, folder] {
            QString err;
            if (!stopSession(folder, &err))
                QMessageBox::warning(this, tr("Stop"), err);
        });
        if (const auto s = m_sessions->sessionFor(folder))
            if (QMenu *dm = discMenu(*s, &m))
                m.addMenu(dm);
    }
    if (versions.size() > 1) {
        QMenu *vm = m.addMenu(tr("Play version"));
        vm->setEnabled(!busy);
        for (const Version &v : versions)
            vm->addAction(v.label.isEmpty() ? v.id : QStringLiteral("%1 (%2)").arg(v.label, v.id), this,
                          [this, folder, id = v.id] { play(folder, id); });
    }
    m.addSeparator();
    m.addAction(QIcon::fromTheme(QStringLiteral("document-edit")), tr("Edit…"), this, [this, folder] { editGame(folder); })
        ->setEnabled(!g->missing);
    m.addAction(QIcon::fromTheme(QStringLiteral("image-x-generic")), tr("Screenshots…"), this,
                [this, folder] { openScreenshots(folder); })
        ->setEnabled(!g->missing);

    // Per-version items act on the default version, or open a submenu.
    auto perVersion = [&](QMenu *parent, const QString &text, const std::function<bool(const Version &)> &applies,
                          const std::function<void(const Version &)> &fn) {
        QList<Version> vs;
        for (const Version &v : versions)
            if (applies(v))
                vs << v;
        if (vs.isEmpty())
            return;
        if (vs.size() == 1) {
            parent->addAction(text, this, [fn, v = vs.first()] { fn(v); });
            return;
        }
        QMenu *sub = parent->addMenu(text);
        for (const Version &v : vs)
            sub->addAction(v.label.isEmpty() ? v.id : QStringLiteral("%1 (%2)").arg(v.label, v.id), this, [fn, v] { fn(v); });
    };
    const Game game = *g;  // the model may reload while the menu is open

    QMenu *open = m.addMenu(QIcon::fromTheme(QStringLiteral("folder-open")), tr("Open"));
    open->addAction(tr("Game folder"), this, [this, folder] { openPath(folder); });
    open->addAction(tr("Screenshots folder"), this, [this, d = g->screenshotsDir()] { openPath(d); });
    open->addAction(tr("Cover folder"), this, [this, d = g->coverDir()] { openPath(d); });
    perVersion(open, tr("Wine prefix"), [](const Version &v) { return v.runner == QLatin1String("wine"); },
               [this, game](const Version &v) { openPath(game.winePrefix(v)); });
    perVersion(open, tr("Data dir"), [](const Version &v) { return v.isArchive(); },
               [this, game](const Version &v) { openPath(game.dataDir(v)); });
    {
        const QStringList logs = broken ? QStringList() : logFiles(game);
        QAction *la = open->addAction(tr("Last log"), this, [this, logs] { openPath(logs.value(0)); });
        la->setEnabled(!logs.isEmpty());
        open->addAction(tr("Logs folder"), this, [this, game] { openPath(game.logsDir()); });
    }

    QMenu *tools = m.addMenu(QIcon::fromTheme(QStringLiteral("tools")), tr("Tools"));
    tools->addAction(tr("Validate"), this, [this, folder] {
        runTool(tr("Validate"), {QStringLiteral("validate"), folder}, [](const QJsonObject &o) {
            QStringList lines;
            for (const QJsonValue &gv : o.value(QLatin1String("games")).toArray())
                for (const QJsonValue &iv : gv.toObject().value(QLatin1String("issues")).toArray()) {
                    const QJsonObject i = iv.toObject();
                    const QString p = i.value(QLatin1String("path")).toString();
                    lines << QStringLiteral("%1: %2%3").arg(i.value(QLatin1String("level")).toString(),
                                                            p.isEmpty() ? QString() : p + QStringLiteral(": "),
                                                            i.value(QLatin1String("message")).toString());
                }
            return lines.isEmpty() ? QObject::tr("No problems found.") : lines.join(QLatin1Char('\n'));
        });
    });
    perVersion(tools, tr("Verify archive"), [](const Version &v) { return v.isArchive(); }, [this, folder](const Version &v) {
        runTool(tr("Verify"), {QStringLiteral("verify"), versionRef(folder, v.id)}, [](const QJsonObject &o) {
            const auto one = [](const QJsonObject &c) {
                const QJsonObject t = c.value(QLatin1String("test")).toObject();
                QString s = QObject::tr("sha256: %1\n").arg(c.value(QLatin1String("sha256")).toString());
                const QJsonValue match = c.value(QLatin1String("match"));
                s += match.isBool() ? (match.toBool() ? QObject::tr("Matches the stored sha256.\n") : QObject::tr("Does NOT match the stored sha256.\n"))
                                    : QObject::tr("No sha256 stored in trebucket.json.\n");
                s += t.value(QLatin1String("ok")).toBool()
                         ? QObject::tr("%1 files read back, no errors.").arg(t.value(QLatin1String("files")).toInteger())
                         : QObject::tr("Archive error: %1").arg(t.value(QLatin1String("error")).toString());
                return s;
            };
            if (!o.contains(QLatin1String("layers")))
                return one(o);
            QStringList parts;
            for (const QJsonValue &c : o.value(QLatin1String("layers")).toArray())
                parts << QObject::tr("Layer %1: %2\n").arg(c.toObject().value(QLatin1String("layer")).toInt() + 1)
                                                      .arg(QFileInfo(c.toObject().value(QLatin1String("archive")).toString()).fileName())
                             + one(c.toObject());
            return parts.join(QLatin1String("\n\n"));
        }, true);
    });
    perVersion(tools, tr("Store archive checksum"), [](const Version &v) {
                   bool missing = false;
                   for (const Layer &l : v.layers)
                       missing = missing || (l.isArchive() && l.sha256.isEmpty());
                   return missing;
               },
               [this, folder](const Version &v) {
                   runTool(tr("Store checksum"), {QStringLiteral("verify"), versionRef(folder, v.id), QStringLiteral("--store")},
                           [](const QJsonObject &o) {
                               if (!o.contains(QLatin1String("layers")))
                                   return QObject::tr("Stored sha256 %1.").arg(o.value(QLatin1String("sha256")).toString());
                               QStringList s;
                               for (const QJsonValue &c : o.value(QLatin1String("layers")).toArray())
                                   if (c.toObject().value(QLatin1String("stored")).toBool())
                                       s << QObject::tr("Stored sha256 %1 for %2.")
                                                .arg(c.toObject().value(QLatin1String("sha256")).toString(),
                                                     QFileInfo(c.toObject().value(QLatin1String("archive")).toString()).fileName());
                               return s.isEmpty() ? QObject::tr("Nothing stored.") : s.join(QLatin1Char('\n'));
                           }, true);
               });
    tools->addSeparator();
    perVersion(tools, tr("Reset saved data…"), [](const Version &v) { return v.isArchive(); }, [this, game](const Version &v) {
        QStringList shared;
        for (const QString &d : game.dataDirs(v))
            shared << game.versionsUsingDataDir(d, v.id);
        shared.removeDuplicates();
        QString text = tr("Move the saved data of \"%1\" aside? The game then starts from the plain archive again.\n\n"
                          "Data dirs are renamed to <dir>.bak-<date>, not deleted.")
                           .arg(v.id);
        if (!shared.isEmpty())
            text += tr("\n\nThe data is shared with %1: it is reset for those too.").arg(shared.join(QLatin1String(", ")));
        if (QMessageBox::warning(this, tr("Reset data"), text, QMessageBox::Reset | QMessageBox::Cancel, QMessageBox::Cancel)
            != QMessageBox::Reset)
            return;
        runTool(tr("Reset data"), {QStringLiteral("data"), versionRef(game.folder, v.id), QStringLiteral("--reset"), QStringLiteral("--yes")},
                [](const QJsonObject &o) {
                    QStringList l;
                    for (const QJsonValue &m : o.value(QLatin1String("moved")).toArray())
                        l << QObject::tr("%1 → %2").arg(m.toObject().value(QLatin1String("dir")).toString(),
                                                        m.toObject().value(QLatin1String("backup")).toString());
                    return l.isEmpty() ? QObject::tr("Nothing was saved yet.") : l.join(QLatin1Char('\n'));
                });
    });
    perVersion(tools, tr("Reset Wine prefix…"), [](const Version &v) { return v.runner == QLatin1String("wine"); },
               [this, game](const Version &v) {
                   const QString prefix = game.winePrefix(v);
                   const bool managed = isManagedPrefix(prefix);
                   QString text = tr("Delete the Wine prefix\n%1\n\nIt is created again on the next launch. Save dirs linked "
                                     "out of the prefix are kept; anything else in it (registry, installed runtimes, saves "
                                     "the game keeps there) is lost.")
                                      .arg(prefix);
                   if (!managed)
                       text += tr("\n\nThis prefix was not created by trebucket.");
                   if (QMessageBox::warning(this, tr("Reset prefix"), text, QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Cancel)
                       != QMessageBox::Discard)
                       return;
                   QStringList args{QStringLiteral("prefix"), versionRef(game.folder, v.id), QStringLiteral("--reset"), QStringLiteral("--yes")};
                   if (!managed)
                       args << QStringLiteral("--force");
                   runTool(tr("Reset prefix"), args, [](const QJsonObject &) { return QObject::tr("Prefix deleted."); });
               });
    perVersion(tools, tr("Convert to archive…"), [](const Version &v) { return !v.isArchive(); }, [this, game](const Version &v) {
        if (QMessageBox::question(this, tr("Convert"),
                                  tr("Pack the folder of \"%1\" into %2/%1.zip and switch the version to archive mode?\n\n"
                                     "The folder is not changed; delete the game files yourself once the archive works.")
                                      .arg(v.id, game.folder))
            != QMessageBox::Yes)
            return;
        runTool(tr("Convert"), {QStringLiteral("convert"), versionRef(game.folder, v.id)}, [](const QJsonObject &o) {
            QString s = QObject::tr("Wrote %1 (%2 files). The version now uses it.").arg(o.value(QLatin1String("archive")).toString(),
                                                                                       countText(o, "files"));
            for (const QJsonValue &w : o.value(QLatin1String("warnings")).toArray())
                s += QStringLiteral("\n• ") + w.toString();
            return s;
        }, true);
    });
    for (QAction *ta : tools->actions())
        ta->setEnabled(!busy || ta->text() == tr("Validate"));
    if (broken)
        for (QAction *ta : tools->actions())
            ta->setEnabled(ta->text() == tr("Validate"));

    m.addSeparator();
    m.addAction(QIcon::fromTheme(QStringLiteral("list-remove")), tr("Remove from library"), this, [this, folder] { removeGame(folder); })
        ->setEnabled(!busy);
    m.exec(m_view->viewport()->mapToGlobal(pos));
}

void MainWindow::showHeaderMenu(const QPoint &pos)
{
    QHeaderView *h = m_view->horizontalHeader();
    QMenu m(this);
    for (int c = 0; c < m_model->columnCount(); ++c) {
        QAction *a = m.addAction(m_model->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString());
        a->setCheckable(true);
        a->setChecked(!h->isSectionHidden(c));
        connect(a, &QAction::toggled, this, [this, h, c](bool on) {
            h->setSectionHidden(c, !on);
            saveLayout();
        });
        if (c == GameModel::Title)
            a->setEnabled(false);
        if (c == GameModel::FixedCount - 1 && m_model->columnCount() > GameModel::FixedCount)
            m.addSeparator();
    }
    m.exec(h->mapToGlobal(pos));
}

// ---- background CLI calls ------------------------------------------------------

void MainWindow::runTool(const QString &title, QStringList args, const std::function<QString(const QJsonObject &)> &summarize,
                         bool showProgress)
{
    args << QStringLiteral("--json");
    auto *p = new QProcess(this);
    p->setProgram(selfExecutable());
    p->setArguments(args);
    p->setStandardInputFile(QProcess::nullDevice());
    QProgressDialog *pd = nullptr;
    if (showProgress) {
        pd = new QProgressDialog(tr("%1…").arg(title), QString(), 0, 0, this);
        pd->setWindowModality(Qt::WindowModal);
        pd->setMinimumDuration(300);
        pd->setAttribute(Qt::WA_DeleteOnClose);
    }
    QPointer<QProgressDialog> pdp(pd);
    connect(p, &QProcess::finished, this, [this, p, pdp, title, summarize](int code, QProcess::ExitStatus st) {
        if (pdp)
            pdp->close();
        const QByteArray out = p->readAllStandardOutput();
        const QByteArray errOut = p->readAllStandardError();
        p->deleteLater();
        const QJsonDocument d = QJsonDocument::fromJson(out);
        if (st != QProcess::NormalExit || (code != 0 && code != 5) || (code == 5 && !d.isObject())) {
            QString msg = QJsonDocument::fromJson(errOut).object().value(QLatin1String("message")).toString();
            if (msg.isEmpty())
                msg = QString::fromUtf8(errOut).trimmed();
            if (msg.isEmpty())
                msg = tr("trebucket %1 failed (exit %2).").arg(p->arguments().value(0)).arg(code);
            QMessageBox::warning(this, title, msg);
            return;
        }
        const QString text = summarize(d.object());
        if (code == 5)
            QMessageBox::warning(this, title, text);
        else if (!text.isEmpty())
            QMessageBox::information(this, title, text);
    });
    connect(p, &QProcess::errorOccurred, this, [this, p, pdp, title](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        if (pdp)
            pdp->close();
        QMessageBox::warning(this, title, p->errorString());
        p->deleteLater();
    });
    p->start();
}

// ---- sessions ----------------------------------------------------------------------

QMenu *MainWindow::discMenu(const SessionInfo &s, QWidget *parent)
{
    const auto discs = sessionDiscs(s);
    if (!discs || !discs->changeable)
        return nullptr;
    auto *m = new QMenu(tr("Change disc"), parent);
    m->setIcon(QIcon::fromTheme(QStringLiteral("media-optical")));
    fillDiscMenu(s, m);
    return m;
}

void MainWindow::fillDiscMenu(const SessionInfo &s, QMenu *m)
{
    const auto discs = sessionDiscs(s);
    if (!discs)
        return;
    const bool running = s.state == QLatin1String("running");
    const QString folder = s.gameFolder;
    const auto change = [this, folder](const QString &drive, const QString &target) {
        QString err;
        if (!m_sessions->changeDisc(folder, drive, target, &err))
            QMessageBox::warning(this, tr("Change disc"), err);
        else
            statusBar()->showMessage(tr("Changing the disc…"), 5000);
    };
    for (const SessionDrive &d : discs->drives) {
        if (discs->drives.size() > 1)
            m->addSection(tr("Drive %1:").arg(d.letter.toUpper()));
        for (int i : d.discs) {
            QAction *a = m->addAction(QStringLiteral("&%1  %2").arg(i + 1).arg(discs->names.value(i)), this,
                                      [change, drive = d.letter, i] { change(drive, QString::number(i + 1)); });
            a->setCheckable(true);
            a->setChecked(i == d.inserted);
            a->setEnabled(running);
        }
        m->addAction(QIcon::fromTheme(QStringLiteral("media-eject")), tr("Eject"), this,
                     [change, drive = d.letter] { change(drive, QStringLiteral("eject")); })
            ->setEnabled(running && d.inserted != -1);
    }
}


void MainWindow::updateSessions()
{
    m_model->setBusy(m_sessions->busyFolders());
    m_proxy->refilter();
    updateDetails();

    auto *l = static_cast<QHBoxLayout *>(m_runningBar->layout());
    while (QLayoutItem *it = l->takeAt(0)) {
        delete it->widget();
        delete it;
    }
    const QList<SessionInfo> ss = m_sessions->sessions();
    for (const SessionInfo &s : ss) {
        auto *lab = new QLabel(QStringLiteral("▶ %1%2 — %3")
                                   .arg(s.title.isEmpty() ? s.gameId : s.title,
                                        s.version.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(s.version), s.state));
        lab->setToolTip(tr("Supervisor pid %1, started %2\nLog: %3").arg(s.pid).arg(s.started, s.log));
        auto *stop = new QToolButton;
        stop->setIcon(QIcon::fromTheme(QStringLiteral("media-playback-stop")));
        stop->setText(tr("Stop"));
        stop->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        stop->setAutoRaise(true);
        const QString folder = s.gameFolder;
        // Stopping may rebuild this bar, and the button with it.
        connect(stop, &QToolButton::clicked, this, [this, folder, stop = QPointer<QToolButton>(stop)] {
            QString err;
            if (!stopSession(folder, &err))
                QMessageBox::warning(this, tr("Stop"), err);
            else if (stop)
                stop->setEnabled(false);
        });
        l->addWidget(lab);
        if (QMenu *dm = discMenu(s, m_runningBar)) {
            auto *disc = new QToolButton;
            disc->setIcon(dm->icon());
            disc->setText(tr("Disc"));
            disc->setToolTip(tr("Change disc"));
            disc->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
            disc->setAutoRaise(true);
            disc->setPopupMode(QToolButton::InstantPopup);
            dm->setParent(disc, dm->windowFlags());
            disc->setMenu(dm);
            // The menu is built when it opens, so it shows the disc in the drive now.
            connect(dm, &QMenu::aboutToShow, this, [this, dm, folder = s.gameFolder] {
                dm->clear();
                if (const auto now = m_sessions->sessionFor(folder))
                    fillDiscMenu(*now, dm);
            });
            l->addWidget(disc);
        }
        l->addWidget(stop);
    }
    if (m_tray)
        m_tray->setToolTip(ss.isEmpty() ? QStringLiteral("trebucket") : tr("trebucket — %n running", nullptr, int(ss.size())));
}

void MainWindow::onSessionEvent(const QString &folder, const QJsonObject &ev)
{
    const QString kind = ev.value(QLatin1String("event")).toString();
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    const QString name = g ? g->title() : folder;
    if (kind == QLatin1String("status"))
        statusBar()->showMessage(QStringLiteral("%1: %2").arg(name, ev.value(QLatin1String("message")).toString()), 10000);
    else if (kind == QLatin1String("progress")) {
        const qint64 total = ev.value(QLatin1String("total")).toInteger();
        const qint64 done = ev.value(QLatin1String("done")).toInteger();
        if (total > 0)
            statusBar()->showMessage(tr("%1: %2 %3%").arg(name, ev.value(QLatin1String("phase")).toString()).arg(done * 100 / total), 10000);
    } else if (kind == QLatin1String("running"))
        statusBar()->showMessage(tr("%1 is running.").arg(name), 5000);
    else if (kind == QLatin1String("checkpoint"))
        statusBar()->showMessage(tr("%1: saved %2 changed, %3 new, %4 deleted.")
                                     .arg(name, countText(ev, "changed"), countText(ev, "new"), countText(ev, "deleted")),
                                 5000);
    else if (kind == QLatin1String("warning"))
        statusBar()->showMessage(QStringLiteral("%1: %2").arg(name, ev.value(QLatin1String("message")).toString()), 15000);
}

void MainWindow::onSessionEnded(const QString &folder, const QJsonObject &r)
{
    m_model->reloadGame(folder);
    updateSessions();
    const QString name = r.value(QLatin1String("game")).toString(folder);
    const Game *g = m_model->gameAt(m_model->rowOf(folder));
    const QString title = g ? g->title() : name;
    if (!r.value(QLatin1String("ok")).toBool()) {
        QString msg = r.value(QLatin1String("message")).toString();
        const QString code = r.value(QLatin1String("error")).toString();
        if (code == QLatin1String("locked"))
            msg = tr("%1 is already running.").arg(title);
        const QString log = r.value(QLatin1String("log")).toString();
        auto *box = new QMessageBox(QMessageBox::Warning, tr("Play"), tr("%1: %2").arg(title, msg), QMessageBox::Ok, this);
        box->setAttribute(Qt::WA_DeleteOnClose);
        QStringList details;
        for (const QJsonValue &w : r.value(QLatin1String("warnings")).toArray())
            details << w.toString();
        if (!details.isEmpty())
            box->setDetailedText(details.join(QLatin1Char('\n')));
        if (!log.isEmpty() && QFileInfo::exists(log)) {
            QPushButton *b = box->addButton(tr("Open log"), QMessageBox::ActionRole);
            connect(b, &QPushButton::clicked, this, [this, log] { openPath(log); });
        }
        box->open();
        if (m_tray && !isVisible())
            m_tray->showMessage(tr("trebucket"), tr("%1: %2").arg(title, msg), QSystemTrayIcon::Warning);
        return;
    }
    QString text = tr("%1 ended after %2.").arg(title, formatDuration(r.value(QLatin1String("playSeconds")).toInteger()));
    const QJsonObject saved = r.value(QLatin1String("saved")).toObject();
    if (!saved.isEmpty()) {
        const int n = saved.value(QLatin1String("changed")).toInt() + saved.value(QLatin1String("new")).toInt()
                      + saved.value(QLatin1String("deleted")).toInt();
        text += QLatin1Char(' ') + (n ? tr("%n change(s) saved.", nullptr, n) : tr("Nothing to save."));
    }
    if (r.contains(QLatin1String("exitCode")) && r.value(QLatin1String("exitCode")).toInt() != 0)
        text += QLatin1Char(' ') + tr("Exit code %1.").arg(r.value(QLatin1String("exitCode")).toInt());
    else if (r.contains(QLatin1String("signal")) && !r.value(QLatin1String("stopped")).toBool())
        text += QLatin1Char(' ') + tr("Killed by signal %1.").arg(r.value(QLatin1String("signal")).toVariant().toString());
    const QJsonArray warnings = r.value(QLatin1String("warnings")).toArray();
    if (!warnings.isEmpty())
        text += QLatin1Char(' ') + tr("%n warning(s), see the log.", nullptr, int(warnings.size()));
    statusBar()->showMessage(text, 20000);
    if (m_tray && !isVisible())
        m_tray->showMessage(tr("trebucket"), text);
}

// ---- table layout ----------------------------------------------------------------

void MainWindow::saveLayout()
{
    QHeaderView *h = m_view->horizontalHeader();
    QStringList cols;
    for (int vis = 0; vis < h->count(); ++vis) {
        const int c = h->logicalIndex(vis);
        cols << QStringLiteral("%1:%2:%3").arg(m_model->columnKey(c)).arg(h->sectionSize(c)).arg(h->isSectionHidden(c) ? 0 : 1);
    }
    QSettings s = guiSettings();
    s.setValue(QStringLiteral("gui/columns"), cols);
    if (h->sortIndicatorSection() >= 0 && h->sortIndicatorSection() < m_model->columnCount()) {
        s.setValue(QStringLiteral("gui/sortColumn"), m_model->columnKey(h->sortIndicatorSection()));
        s.setValue(QStringLiteral("gui/sortOrder"), int(h->sortIndicatorOrder()));
    }
}

void MainWindow::restoreLayout()
{
    QHeaderView *h = m_view->horizontalHeader();
    QSettings s = guiSettings();
    const QStringList cols = s.value(QStringLiteral("gui/columns")).toStringList();
    QHash<QString, int> byKey;
    for (int c = 0; c < m_model->columnCount(); ++c)
        byKey.insert(m_model->columnKey(c), c);
    if (cols.isEmpty()) {
        for (const QString &k : kHiddenByDefault)
            if (byKey.contains(k))
                h->setSectionHidden(byKey.value(k), true);
        h->resizeSection(GameModel::Title, 320);
    } else {
        int pos = 0;
        QSet<int> seen;
        for (const QString &entry : cols) {
            const int c2 = int(entry.lastIndexOf(QLatin1Char(':')));
            const int c1 = int(entry.lastIndexOf(QLatin1Char(':'), c2 - 1));
            if (c1 <= 0)
                continue;
            const QString key = entry.left(c1);
            if (!byKey.contains(key))
                continue;
            const int c = byKey.value(key);
            seen.insert(c);
            h->moveSection(h->visualIndex(c), pos++);
            const int w = entry.mid(c1 + 1, c2 - c1 - 1).toInt();
            if (w > 0)
                h->resizeSection(c, w);
            h->setSectionHidden(c, entry.mid(c2 + 1) == QLatin1String("0") && c != GameModel::Title);
        }
        // New custom columns start hidden at the end.
        for (int c = GameModel::FixedCount; c < m_model->columnCount(); ++c)
            if (!seen.contains(c))
                h->setSectionHidden(c, true);
    }
    const QString sortKey = s.value(QStringLiteral("gui/sortColumn"), QStringLiteral("title")).toString();
    const auto order = Qt::SortOrder(s.value(QStringLiteral("gui/sortOrder"), int(Qt::AscendingOrder)).toInt());
    m_view->sortByColumn(byKey.value(sortKey, GameModel::Title), order);
}

// ---- local copy (offline play) -----------------------------------------------------

namespace {

QString onlineState(bool configOnline, QStringList offlineFolders)
{
    for (QString &f : offlineFolders)
        f = QDir::cleanPath(f);
    std::sort(offlineFolders.begin(), offlineFolders.end());
    return QString::number(configOnline) + QLatin1Char('\n') + offlineFolders.join(QLatin1Char('\n'));
}

} // namespace

void MainWindow::syncFinished(const SyncReport &r)
{
    if (!r.enabled)
        return;
    if (!r.errors.isEmpty())
        statusBar()->showMessage(tr("Syncing the local copy: %1").arg(r.errors.first()), 15000);
    else if (!r.conflicts.isEmpty())
        statusBar()->showMessage(tr("Syncing the local copy: %n file(s) changed on both sides; the share kept its version", nullptr,
                                    int(r.conflicts.size())),
                                 15000);
    const QString state = onlineState(r.configOnline, r.offlineGames);
    const bool onlineChanged = state != m_onlineState;
    if (configDir() != m_configDir) {
        applyConfigDir();   // the share went away or came back
        return;
    }
    if (onlineChanged || r.changedShare() || r.removed > 0) {
        m_pendingLibrary = true;   // reload (and rewatch: folders came back or went away)
        m_pendingProfiles = true;
        m_debounce->start();
    }
    updateOfflineState();
}

void MainWindow::updateOfflineState()
{
    if (!localCopyEnabled()) {
        m_onlineState.clear();
        m_offlineLabel->setVisible(false);
        m_conflictsButton->setVisible(false);
        return;
    }
    const bool configOffline = configDirOffline();
    QStringList offline;
    for (const Game &g : m_model->games())
        if (g.offline)
            offline << g.folder;
    m_onlineState = onlineState(!configOffline, offline);
    if (configOffline) {
        m_offlineLabel->setText(tr("Offline: %1 cannot be reached, using the local copy").arg(configDirTarget()));
        m_offlineLabel->setToolTip(tr("Changes made here are kept in %1 and copied to the share once it is back. "
                                      "Only kept builds can be played.")
                                       .arg(localCopyDir()));
    } else if (!offline.isEmpty()) {
        m_offlineLabel->setText(tr("%n game folder(s) offline", nullptr, int(offline.size())));
        m_offlineLabel->setToolTip(tr("These cannot be reached; their kept builds play here and save to the local copy:\n%1")
                                       .arg(offline.join(QLatin1Char('\n'))));
    }
    m_offlineLabel->setVisible(configOffline || !offline.isEmpty());
    const int n = int(LocalCopy::conflicts().size());
    m_conflictsButton->setText(tr("%n sync conflict(s)", nullptr, n));
    m_conflictsButton->setVisible(n > 0);
}

void MainWindow::showConflicts()
{
    QDialog d(this);
    d.setWindowTitle(tr("Sync conflicts"));
    d.resize(860, 380);
    auto *lay = new QVBoxLayout(&d);
    auto *hint = new QLabel(tr("These files changed both on this machine and on the share since the last sync. "
                               "The share kept its version; this machine's is saved as a copy. "
                               "Pick which one stays: the other is deleted."));
    hint->setWordWrap(true);
    lay->addWidget(hint);
    auto *tree = new QTreeWidget;
    tree->setHeaderLabels({tr("File"), tr("Game"), tr("Changed here"), tr("This machine's copy")});
    tree->setRootIsDecorated(false);
    tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    tree->setAlternatingRowColors(true);
    lay->addWidget(tree);
    auto *busy = new QLabel(tr("A sync is running; wait for it to finish."));
    lay->addWidget(busy);
    auto *box = new QDialogButtonBox(QDialogButtonBox::Close);
    QPushButton *mine = box->addButton(tr("Use this machine's"), QDialogButtonBox::ActionRole);
    mine->setToolTip(tr("The copy made here replaces the shared file"));
    QPushButton *shared = box->addButton(tr("Keep the share's"), QDialogButtonBox::ActionRole);
    shared->setToolTip(tr("The copy made here is deleted"));
    lay->addWidget(box);
    connect(box, &QDialogButtonBox::rejected, &d, &QDialog::reject);

    const auto fill = [&] {
        tree->clear();
        const QList<SyncConflict> list = LocalCopy::conflicts();
        for (int i = 0; i < list.size(); ++i) {
            const SyncConflict &c = list[i];
            const QDateTime when = QDateTime::fromString(c.when, Qt::ISODate);
            auto *it = new QTreeWidgetItem(
                tree, {c.file, c.game.isEmpty() ? tr("(config)") : QFileInfo(c.game).fileName(),
                       when.isValid() ? QLocale().toString(when.toLocalTime(), QLocale::ShortFormat) : c.when, c.copy});
            it->setData(0, Qt::UserRole, i);
            it->setToolTip(0, c.file);
            it->setToolTip(3, c.copy);
        }
        for (int col = 0; col < 3; ++col)
            tree->resizeColumnToContents(col);
        if (tree->topLevelItemCount() > 0)
            tree->topLevelItem(0)->setSelected(true);
        return !list.isEmpty();
    };
    const auto refresh = [&] {
        const bool running = m_sync->busy();
        const bool any = !tree->selectedItems().isEmpty();
        busy->setVisible(running);
        mine->setEnabled(!running && any);
        shared->setEnabled(!running && any);
    };
    // Resolving takes the sync lock: hold the timer off while open.
    m_sync->pause();
    connect(m_sync, &SyncRunner::finished, &d, [&] { QTimer::singleShot(0, &d, refresh); });
    connect(tree, &QTreeWidget::itemSelectionChanged, &d, refresh);
    const auto apply = [&](bool useLocal) {
        QList<int> rows;
        for (QTreeWidgetItem *it : tree->selectedItems())
            rows << it->data(0, Qt::UserRole).toInt();
        if (rows.isEmpty())
            return;
        const QString q = useLocal
                              ? tr("Replace %n shared file(s) with this machine's copy? The share's version is deleted.", nullptr, int(rows.size()))
                              : tr("Delete this machine's copy of %n file(s) and keep the share's?", nullptr, int(rows.size()));
        if (QMessageBox::question(&d, d.windowTitle(), q) != QMessageBox::Yes)
            return;
        // Later indexes first: resolving one renumbers those after it.
        std::sort(rows.begin(), rows.end(), std::greater<int>());
        QStringList errors;
        for (int i : std::as_const(rows)) {
            QString err;
            if (!LocalCopy::resolve(i, useLocal, &err))
                errors << err;
        }
        if (!errors.isEmpty())
            QMessageBox::warning(&d, d.windowTitle(), errors.join(QLatin1Char('\n')));
        if (useLocal) {
            m_pendingLibrary = true;   // shared files changed under the window
            m_pendingProfiles = true;
            m_debounce->start();
        }
        if (!fill())
            d.accept();
        refresh();
    };
    connect(mine, &QPushButton::clicked, &d, [&] { apply(true); });
    connect(shared, &QPushButton::clicked, &d, [&] { apply(false); });
    if (fill()) {
        refresh();
        d.exec();
    }
    updateOfflineState();
    m_sync->start();
}

// ---- file watching -----------------------------------------------------------------

void MainWindow::rewatch()
{
    if (!m_inotify.isValid())
        return;
    for (auto it = m_watches.begin(); it != m_watches.end(); ++it)
        m_inotify.removeWatch(it.key());
    m_watches.clear();
    const quint32 fileMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_CREATE;
    mkpath(configDir());
    int wd = m_inotify.addWatch(configDir(), fileMask);
    if (wd >= 0)
        m_watches.insert(wd, kConfigWatch);
    // The local settings (with the config folder pointer) stay in the
    // default folder.
    if (canonicalFolder(defaultConfigDir()) != canonicalFolder(configDir())) {
        mkpath(defaultConfigDir());
        wd = m_inotify.addWatch(defaultConfigDir(), fileMask);
        if (wd >= 0)
            m_watches.insert(wd, kLocalWatch);
    }
    mkpath(sessionsDir());
    wd = m_inotify.addWatch(sessionsDir(), fileMask);
    if (wd >= 0)
        m_watches.insert(wd, kSessionsWatch);
    for (const Game &g : m_model->games()) {
        if (g.offline)
            continue;   // a dead mount: an inotify_add_watch on it can hang
        wd = m_inotify.addWatch(g.folder, fileMask | IN_DELETE_SELF | IN_MOVE_SELF);
        if (wd >= 0)
            m_watches.insert(wd, g.folder);
    }
}

void MainWindow::onInotify()
{
    for (const Inotify::Event &e : m_inotify.read()) {
        if (e.mask & IN_Q_OVERFLOW) {
            m_pendingLibrary = true;
            m_pendingSessions = true;
            continue;
        }
        const auto it = m_watches.constFind(e.wd);
        if (it == m_watches.constEnd())
            continue;
        if (*it == kSessionsWatch) {
            m_pendingSessions = true;
        } else if (*it == kConfigWatch || *it == kLocalWatch) {
            if (*it == kConfigWatch && e.name.startsWith(QLatin1String("library.json")))
                m_pendingLibrary = true;
            if (e.name.startsWith(QLatin1String("trebucket.conf")))
                m_pendingConfig = true;   // also the local choice of profile
            if (*it == kConfigWatch && e.name.startsWith(QLatin1String("profiles.json")))
                m_pendingProfiles = true;
            if (e.name.startsWith(QLatin1String("remote.json")))
                m_pendingLibrary = true;   // remote games come from this machine's remote.json
        } else if (e.mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) {
            m_pendingLibrary = true;  // the folder went away: reload marks it missing
        } else if (e.name == QLatin1String(kGameFile)
                   || (e.name.startsWith(QLatin1String("stats.")) && e.name.endsWith(QLatin1String(".json")))) {
            m_pendingFolders.insert(*it);
        }
    }
    m_debounce->start();
}

void MainWindow::flushChanges()
{
    if (m_pendingConfig) {
        m_pendingConfig = false;
        if (configDir() != m_configDir) {   // e.g. `trebucket config dir` from a shell
            applyConfigDir();
            m_pendingLibrary = false;
        } else {
            m_model->recheckRunners();   // e.g. `trebucket config runner` from a shell
            updateDetails();
            m_pendingProfiles = true;    // e.g. `trebucket profile use` from a shell
        }
    }
    if (m_pendingProfiles) {
        m_pendingProfiles = false;
        const QString before = m_profileShown;
        refreshProfiles();
        if (m_profileShown != before)
            profileChanged();
    }
    // Taken first: what changes while these are handled is for the next
    // round, and the set is not walked while it can grow.
    const bool library = std::exchange(m_pendingLibrary, false);
    const bool sessions = std::exchange(m_pendingSessions, false);
    auto folders = std::exchange(m_pendingFolders, {});
    if (library) {
        m_model->reload();
        rewatch();
        folders.clear();
    }
    for (const QString &f : std::as_const(folders)) {
        m_model->reloadGame(f);
        if (QPointer<EditDialog> d = m_editors.value(f); d)
            d->fileChangedOnDisk();
    }
    if (sessions)
        m_sessions->refresh();
    if (library || !folders.isEmpty())
        m_proxy->refilter();
}

// ---- profiles ----------------------------------------------------------------------

void MainWindow::refreshProfiles()
{
    const Profiles all = Profiles::loadOrEmpty();
    const ProfileState st = profileState();
    m_profileShown = st.id;
    const QSignalBlocker block(m_profile);
    m_profile->clear();
    m_profileAction->setVisible(!all.isEmpty());
    if (all.isEmpty())
        return;
    if (st.id.isEmpty())
        m_profile->addItem(QIcon::fromTheme(QStringLiteral("dialog-question")), tr("Who is playing?"), QString());
    for (const Profile &p : all.list)
        m_profile->addItem(QIcon::fromTheme(QStringLiteral("user-identity")), p.displayName(), p.id);
    m_profile->setCurrentIndex(qMax(0, m_profile->findData(st.id)));
    if (!st.error.isEmpty())
        statusBar()->showMessage(st.error, 15000);
}

void MainWindow::switchProfile(const QString &id)
{
    if (id.isEmpty() || id == m_profileShown)
        return;
    // A --profile given to the window counts until the first pick here.
    qunsetenv("TREBUCKET_PROFILE");
    setLocalProfile(id);
    refreshProfiles();
    profileChanged();
}

void MainWindow::profileChanged()
{
    // Play time, screenshots and data dirs are the profile's own.
    for (const QPointer<ScreenshotGallery> &d : std::as_const(m_galleries))
        if (d)
            d->close();
    m_model->reload();
    m_proxy->refilter();
    updateDetails();
    if (!m_profileShown.isEmpty())
        statusBar()->showMessage(tr("Playing as %1.").arg(m_profile->currentText()), 5000);
}

// ---- tray --------------------------------------------------------------------------

void MainWindow::setupTray()
{
    const bool want = setting(QStringLiteral("gui/tray"), false).toBool() && QSystemTrayIcon::isSystemTrayAvailable();
    if (!want) {
        if (m_tray)
            delete m_tray->contextMenu();
        delete m_tray;
        m_tray = nullptr;
        return;
    }
    if (m_tray)
        return;
    m_tray = new QSystemTrayIcon(windowIcon().isNull() ? QIcon::fromTheme(QStringLiteral("applications-games")) : windowIcon(), this);
    auto *menu = new QMenu(this);
    menu->addAction(tr("Show"), this, [this] {
        show();
        raise();
        activateWindow();
    });
    menu->addAction(tr("Quit"), this, [this] {
        m_quitting = true;
        close();
    });
    m_tray->setContextMenu(menu);
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
        if (r != QSystemTrayIcon::Trigger)
            return;
        if (isVisible() && !isMinimized())
            hide();
        else {
            showNormal();
            raise();
            activateWindow();
        }
    });
    m_tray->show();
    updateSessions();
}

} // namespace tb
