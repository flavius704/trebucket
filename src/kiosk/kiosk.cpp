// SPDX-License-Identifier: EUPL-1.2
#include "kiosk.h"

#include "core/settings.h"
#include "core/build.h"
#include "core/discs.h"
#include "core/game.h"
#include "core/localcopy.h"
#include "core/players.h"
#include "core/profiles.h"
#include "core/projectilerun.h"
#include "core/remote.h"
#include "core/util.h"
#include "activate.h"
#include "bluetooth.h"
#include "network.h"
#include "gamefilter.h"
#include "shared/gamekeys.h"
#include "gamelist.h"
#include "kioskprefs.h"
#include "padinput.h"
#include "shared/audiooutputs.h"
#include "shared/volume.h"
#include "shared/power.h"
#include "shared/frontbridge.h"
#include "volumekeys.h"
#include "volumeoverlay.h"
#include "shared/doclinks.h"
#include "shared/images.h"
#include "shared/projectilejob.h"
#include "shared/quitsignals.h"
#include "shared/remotejob.h"
#include "shared/sessionmanager.h"
#include "shared/syncrunner.h"
#ifdef TREBUCKET_HAVE_SDL
#include "sdlpad.h"
#endif

#include <QKeyEvent>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonObject>
#include <QLocale>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QThread>
#include <QTime>
#include <QTimer>
#include <QUrl>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>

namespace tb {

Kiosk::Kiosk(QObject *parent) : QObject(parent)
{
    m_games = new GameList(this);
    m_filter = new GameFilter(this);
    m_filter->setSourceModel(m_games);
    m_sessions = new SessionManager(this);
    m_bluetooth = new Bluetooth(this);
    m_network = new Network(this);
    m_gameKeys = new GameKeys(this);
    connect(m_gameKeys, &GameKeys::said, this, &Kiosk::sayOverGame);
    connect(m_sessions, &SessionManager::sessionsChanged, this, [this] {
        m_games->setSessions(m_sessions->sessions(), m_sessions->busyFolders());
        m_gameKeys->setSessions(m_sessions->sessions());
        if (m_window)
            pausePadMapping(m_window->isActive());
    });
    connect(m_sessions, &SessionManager::sessionEvent, this, &Kiosk::onEvent);
    connect(m_sessions, &SessionManager::sessionEnded, this, &Kiosk::onEnded);
    connect(m_sessions, &SessionManager::discChanged, this, [this](const QString &folder, bool ok, const QString &msg) {
        const auto s = m_sessions->sessionFor(folder);
        const QString name = s && !s->title.isEmpty() ? s->title : QFileInfo(folder).fileName();
        Q_EMIT notify(QStringLiteral("%1: %2").arg(name, msg), !ok);
    });
    m_pad = new PadInput(this);
    connect(m_pad, &PadInput::homePressed, this, &Kiosk::onHome);
    m_volume = new Volume(this);
    m_powerCtl = new Power(this);
    connect(m_powerCtl, &Power::changed, this, &Kiosk::powerActionsChanged);
    m_audio = new AudioOutputs(this);
    // The volume is the default output's: another default, another level.
    connect(m_audio, &AudioOutputs::changed, m_volume, &Volume::refresh);
    connect(m_audio, &AudioOutputs::forced, this, [this](const QString &label) {
        if (m_window && m_window->isActive())
            Q_EMIT notify(tr("Sound back on %1").arg(label), false);
    });
    m_volumeKeys = new VolumeKeys(this);
    connect(m_pad, &PadInput::volumeAsked, m_volume, &Volume::step);
    connect(m_volumeKeys, &VolumeKeys::pressed, m_volume, &Volume::step);
    connect(m_volumeKeys, &VolumeKeys::modeChanged, this, &Kiosk::volumeKeysChanged);
    // In the kiosk while it is in front, else over the game.
    connect(m_volume, &Volume::shown, this, [this] {
        if (m_window && !m_window->isActive())
            showVolumeOverlay();
        else
            Q_EMIT volumeShown();
    });
    m_prefs = KioskPrefs().toMap();
}

Kiosk::~Kiosk() = default;

QObject *Kiosk::games() const
{
    return m_games;
}

QObject *Kiosk::filter() const
{
    return m_filter;
}

QVariantMap Kiosk::prefs() const
{
    return m_prefs;
}

bool Kiosk::canShowPdf() const
{
#ifdef TREBUCKET_HAVE_PDF
    return true;
#else
    return false;
#endif
}

QString Kiosk::version() const
{
    return QStringLiteral(TREBUCKET_VERSION);
}

bool Kiosk::syncEnabled() const
{
    return localCopyEnabled();
}

// The preferences and favourites of whoever plays now.
void Kiosk::loadPrefs()
{
    const KioskPrefs p = KioskPrefs::load(m_needsProfile ? QString() : m_profile);
    m_games->setFavorites(p.favorites);
    m_filter->setSortBy(p.sort);
    m_filter->setHideUnplayable(p.hideUnplayable);
    const QVariantMap map = p.toMap();
    if (map != m_prefs) {
        m_prefs = map;
        Q_EMIT prefsChanged();
    }
}

bool Kiosk::setPref(const QString &key, const QVariant &value)
{
    if (m_needsProfile)
        return false;
    bool valid = true;
    QString err;
    if (!KioskPrefs::modify(m_profile, [&](KioskPrefs &p) { valid = p.set(key, value); }, &err)) {
        Q_EMIT notify(tr("Cannot save the settings: %1").arg(err), true);
        return false;
    }
    if (!valid)
        return false;
    loadPrefs();
    return true;
}

void Kiosk::toggleFavorite(const QString &folder)
{
    const Game *g = m_games->game(folder);
    if (!g || m_needsProfile)
        return;
    const QString id = g->id(), title = g->title();
    bool added = false;
    QString err;
    if (!KioskPrefs::modify(m_profile, [&](KioskPrefs &p) {
            added = !p.favorites.removeAll(id);
            if (added)
                p.favorites << id;
        }, &err)) {
        Q_EMIT notify(tr("Cannot save the favourites: %1").arg(err), true);
        return;
    }
    loadPrefs();
    Q_EMIT notify(added ? tr("%1 is a favourite").arg(title) : tr("%1 is no longer a favourite").arg(title), false);
}

QVariantMap Kiosk::details(const QString &folder) const
{
    const Game *g = m_games->game(folder);
    if (!g)
        return {};
    const QModelIndex row = m_games->index(m_games->indexOf(folder), 0);
    QVariantMap m;
    m.insert(QStringLiteral("notes"), g->str("notes").trimmed());
    m.insert(QStringLiteral("markdown"), g->str("notesFormat") != QLatin1String("plain"));
    QVariantList facts;
    const auto fact = [&facts](const QString &label, const QString &value) {
        if (!value.trimmed().isEmpty())
            facts << QVariantMap{{QStringLiteral("label"), label}, {QStringLiteral("value"), value.trimmed()}};
    };
    fact(tr("Developer"), g->str("developer"));
    fact(tr("Publisher"), g->str("publisher"));
    if (const int y = row.data(GameList::YearRole).toInt(); y > 0)
        fact(tr("Year"), QString::number(y));
    fact(tr("Genre"), g->str("genre"));
    fact(tr("Platform"), g->str("platform"));
    fact(tr("Played"), row.data(GameList::PlayTimeRole).toString());
    fact(tr("Last played"), row.data(GameList::LastPlayedRole).toString());
    m.insert(QStringLiteral("facts"), facts);
    QVariantList shots;
    for (const ImageFile &f : imageFilesIn(g->screenshotsDir(m_needsProfile ? QString() : m_profile)))
        shots << QUrl::fromLocalFile(f.path).toString();
    m.insert(QStringLiteral("screenshots"), shots);
    QVariantList links;
    const QList<Link> ls = g->links();
    for (int i = 0; i < ls.size(); ++i) {
        const Link &l = ls.at(i);
        const QString title = l.title.isEmpty() ? QFileInfo(l.url).fileName() : l.title;
        links << QVariantMap{{QStringLiteral("title"), title.isEmpty() ? l.url : title},
                             {QStringLiteral("kind"), linkKind(l)},
                             {QStringLiteral("index"), i}};
    }
    m.insert(QStringLiteral("links"), links);
    m.insert(QStringLiteral("backdrop"), shots.isEmpty() ? row.data(GameList::CoverRole) : shots.first());
    return m;
}

void Kiosk::openLink(const QString &folder, int index)
{
    const Game *gp = m_games->game(folder);
    if (!gp)
        return;
    const QList<Link> links = gp->links();
    if (index < 0 || index >= links.size())
        return;
    const Link link = links.at(index);
    const QString kind = linkKind(link);
    const QString title = link.title.isEmpty() ? QFileInfo(link.url).fileName() : link.title;
    if (kind == QLatin1String("web")) {
        Q_EMIT notify(tr("%1 is on the web: %2").arg(title, link.url), false);
        return;
    }
    if (kind == QLatin1String("other") || (kind == QLatin1String("pdf") && !canShowPdf())) {
        Q_EMIT notify(tr("%1 cannot be shown here: open it in the window").arg(title), true);
        return;
    }
    if (m_opening > 0)
        return;
    if (!link.archive.isEmpty())
        Q_EMIT notify(tr("Unpacking %1…").arg(title), false);
    struct Result {
        QString file, error;
    };
    auto res = std::make_shared<Result>();
    const Game game = *gp;
    ++m_opening;
    QThread *t = QThread::create([game, link, res] { res->file = linkFile(game, link, &res->error); });
    connect(t, &QThread::finished, this, [this, t, res, folder, index, title, kind] {
        t->deleteLater();
        --m_opening;
        if (res->file.isEmpty())
            Q_EMIT notify(tr("%1: %2").arg(title, res->error), true);
        else
            Q_EMIT linkOpened(folder, index, title, kind, QUrl::fromLocalFile(res->file));
    });
    t->start();
}

QString Kiosk::readText(const QUrl &url) const
{
    return url.isLocalFile() ? readTextDocument(url.toLocalFile()) : QString();
}

QString Kiosk::addProfile(const QString &name)
{
    if (!m_canManageProfiles)
        return tr("Only an admin can change the profiles");
    const ProfileOp op = tb::addProfile(name.simplified());
    if (!op.ok)
        return op.error;
    reload();
    Q_EMIT notify(tr("Profile %1 added").arg(op.profile.displayName()), false);
    return {};
}

QVariantMap Kiosk::addLocalProfile(const QString &name)
{
    const ProfileOp op = tb::addProfile(name.simplified(), QString(), false, QString(), false, true);
    if (!op.ok)
        return {{QStringLiteral("error"), op.error}};
    refreshProfiles();
    Q_EMIT notify(tr("Local profile %1 added").arg(op.profile.displayName()), false);
    return {{QStringLiteral("id"), op.profile.id}};
}

QString Kiosk::renameProfile(const QString &id, const QString &name)
{
    if (!m_canManageProfiles)
        return tr("Only an admin can change the profiles");
    const ProfileOp op = tb::renameProfile(id, name.simplified());
    if (!op.ok)
        return op.error;
    refreshProfiles();
    return {};
}

QString Kiosk::removeProfile(const QString &id)
{
    if (!m_canManageProfiles)
        return tr("Only an admin can change the profiles");
    const ProfileOp op = tb::removeProfile(id);
    if (!op.ok)
        return op.error;
    // Whoever plays here was this one: someone has to be picked again.
    if (id == m_profile)
        setLocalProfile(QString());
    reload();
    Q_EMIT notify(tr("Profile %1 removed").arg(op.profile.displayName()), false);
    return {};
}

QVariantMap Kiosk::powerActions() const { return m_powerCtl->actions(); }

bool Kiosk::codeExecutionAllowed() const { return tb::codeExecutionAllowed(); }

QString Kiosk::forbidCodeExecution()
{
    QString err;
    tb::forbidCodeExecution(&err);
    Q_EMIT codeExecutionChanged();
    return err;
}

bool Kiosk::gamesNetworkBlocked() const { return tb::gamesNetworkBlocked(); }

void Kiosk::setGamesNetworkBlocked(bool on)
{
    setSetting(QStringLiteral("network/blockGames"), on ? QVariant(true) : QVariant());
    m_games->refreshNetwork();
    Q_EMIT gamesNetworkChanged();
}

bool Kiosk::gamesMayLiftNetworkBlock() const { return tb::gamesMayLiftNetworkBlock(); }

void Kiosk::setGamesMayLiftNetworkBlock(bool on)
{
    setSetting(QStringLiteral("network/allowGameOverride"), on ? QVariant(true) : QVariant());
    m_games->refreshNetwork();
    Q_EMIT gamesNetworkChanged();
}

QString Kiosk::gamesFolder() const { return setting(QStringLiteral("library/gamesDir")).toString(); }

void Kiosk::setGamesFolder(const QString &path)
{
    setSetting(QStringLiteral("library/gamesDir"), path);
    Q_EMIT gamesFolderChanged();
}

QVariantMap Kiosk::browse(const QString &path, const QString &mode) const
{
    QString folder = path.isEmpty() ? QDir::homePath() : path;
    while (!QFileInfo(folder).isDir() && !QDir(folder).isRoot())
        folder = QFileInfo(folder).absolutePath();
    QDir d(folder);
    QStringList filters;
    if (mode == QLatin1String("projectile"))
        filters << QStringLiteral("*.projectile") << QStringLiteral("*.zip");
    QVariantList entries;
    const auto add = [&entries](const QFileInfo &f) {
        entries.append(QVariantMap{{QStringLiteral("name"), f.fileName()},
                                   {QStringLiteral("path"), f.absoluteFilePath()},
                                   {QStringLiteral("dir"), f.isDir()}});
    };
    const QDir::SortFlags sort = QDir::Name | QDir::IgnoreCase;
    for (const QFileInfo &f : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, sort))
        add(f);
    if (mode != QLatin1String("folder"))
        for (const QFileInfo &f : d.entryInfoList(filters, QDir::Files, sort))
            add(f);
    QDir up(d);
    return {{QStringLiteral("path"), d.absolutePath()},
            {QStringLiteral("parent"), up.cdUp() ? up.absolutePath() : QString()},
            {QStringLiteral("entries"), entries}};
}

ProjectileJob *Kiosk::projectileJob()
{
    if (m_projectile)
        return m_projectile;
    m_projectile = new ProjectileJob(this);
    if (!m_projectileProgram.isEmpty())
        m_projectile->setProgram(m_projectileProgram);
    connect(m_projectile, &ProjectileJob::inspected, this, [this](const QJsonObject &preview, const QString &error) {
        if (preview.isEmpty()) {
            Q_EMIT projectileInspected({}, error);
            return;
        }
        QStringList lines{projectile::trustNotice(), QString()};
        lines += projectileFacts(preview, gamesFolder());
        lines << QString() << tr("The script:") << QString();
        lines += preview.value(QLatin1String("script")).toString().split(QLatin1Char('\n'));
        Q_EMIT projectileInspected({{QStringLiteral("lines"), lines},
                                    {QStringLiteral("wantsNetwork"), projectileWantsNetwork(preview)}},
                                   QString());
    });
    connect(m_projectile, &ProjectileJob::line, this, [this](const QString &text, bool) {
        Q_EMIT projectileLine(text);
    });
    connect(m_projectile, &ProjectileJob::progress, this, [this](const QString &what, qint64 done, qint64 total) {
        Q_EMIT projectileProgress(what, total > 0 ? double(done) / double(total) : -1);
    });
    connect(m_projectile, &ProjectileJob::asked, this,
            [this](const QString &kind, const QString &text, const QString &) { Q_EMIT projectileAsked(kind, text); });
    connect(m_projectile, &ProjectileJob::fileAsked, this, &Kiosk::projectileFileAsked);
    connect(m_projectile, &ProjectileJob::folderAsked, this, &Kiosk::projectileFolderAsked);
    connect(m_projectile, &ProjectileJob::discAsked, this,
            [this](const QString &text, const QJsonArray &drives, const QString &media) {
                Q_EMIT projectileDiscAsked(text, drives.toVariantList(), media);
            });
    connect(m_projectile, &ProjectileJob::finished, this,
            [this](const QString &outcome, const QString &message, const QJsonObject &report) {
                Q_EMIT projectileEnded(projectileSummary(report) << projectileEnding(outcome, message, report));
                if (report.contains(QLatin1String("game")))
                    reload();
            });
    return m_projectile;
}

void Kiosk::projectileInspect(const QString &file) { projectileJob()->inspect(file); }

void Kiosk::projectileStart(const QString &file, const QString &collection, bool network)
{
    projectileJob()->start(file, collection, network);
}

void Kiosk::projectileAnswer(bool yes) { projectileJob()->answer(yes); }

void Kiosk::projectileAnswerFile(const QString &path) { projectileJob()->answerFile(path); }

void Kiosk::projectileCancel() { projectileJob()->cancel(); }

void Kiosk::power(const QString &action)
{
    if (!Power::isAction(action))
        return;
    if (!m_sessions->sessions().isEmpty() || !m_starting.isEmpty()) {
        Q_EMIT notify(tr("A game is running: stop it first"), true);
        return;
    }
    m_powerCtl->run(action, [this](const QString &e) {
        if (!e.isEmpty())
            Q_EMIT notify(tr("The system refused: %1").arg(e), true);
    });
}

void Kiosk::syncNow()
{
    if (!localCopyEnabled()) {
        Q_EMIT notify(tr("No local copy is set up"), false);
        return;
    }
    if (m_sync) {
        m_syncStatus = tr("Syncing…");
        Q_EMIT offlineChanged();
        m_sync->run();
    }
}

bool Kiosk::init(QString *err, QString *listenErr)
{
    refreshProfiles();
    QStringList skipped;
    if (!m_games->reload(&skipped, err))
        return false;
    m_games->setSessions(m_sessions->sessions(), m_sessions->busyFolders());
    QString e;
    if (!m_sessions->listen(&e) && listenErr)
        *listenErr = e;
    startBridge();
    SessionManager::pruneKeptBuilds();
    m_configDir = configDir();
    setOffline(localCopyEnabled() && configDirOffline(), 0);
    m_sync = new SyncRunner(this);
    connect(m_sync, &SyncRunner::finished, this, &Kiosk::syncFinished);
    m_sync->start();
    m_powerCtl->query();
    m_volume->refresh();
    m_audio->start();
    // `trebucket kiosk volume up|down|mute` (for a key binding of the
    // window manager's, say).
    // `trebucket kiosk volume`: answered once the level is read back.
    m_sessions->setExtraRequests([this](const QJsonObject &req, const SessionManager::ExtraReply &reply) {
        if (req.value(QLatin1String("cmd")).toString() != QLatin1String("volume"))
            return false;
        if (!m_volume->available()) {
            reply({{QStringLiteral("error"), QStringLiteral("no_volume")},
                   {QStringLiteral("message"), QStringLiteral("the kiosk found neither wpctl nor pactl")},
                   {QStringLiteral("exit"), 1}});
            return true;
        }
        const QString step = req.value(QLatin1String("step")).toString();
        if (!step.isEmpty() && !m_volume->step(step)) {
            reply({{QStringLiteral("error"), QStringLiteral("usage")},
                   {QStringLiteral("message"), QStringLiteral("unknown volume step '%1'").arg(step)},
                   {QStringLiteral("exit"), 2}});
            return true;
        }
        const QPointer<Volume> v(m_volume);
        m_volume->whenRead([v, reply] {
            if (v)
                reply({{QStringLiteral("event"), QStringLiteral("volume")},
                       {QStringLiteral("level"), v->level()},
                       {QStringLiteral("muted"), v->muted()}});
        });
        return true;
    });
    return true;
}

// `trebucket serve` (Home Assistant) asks for launches, keys, the volume
// and so on through frontbridge.h.
void Kiosk::startBridge()
{
    FrontBridge::Parts parts;
    parts.kind = QStringLiteral("kiosk");
    parts.sessions = m_sessions;
    parts.volume = m_volume;
    parts.audio = m_audio;
    parts.power = m_powerCtl;
    parts.gameKeys = m_gameKeys;
    parts.launch = [this](const QString &folder, const QString &version, const QString &profile, bool update) {
        return launchFor(folder, version, update, profile);
    };
    parts.stop = [this](const QString &folder) {
        stop(folder);
        return QString();
    };
    parts.profile = [this] { return m_profile; };
    parts.pickProfile = [this](const QString &id) {
        if (!m_starting.isEmpty() || !m_sessions->sessions().isEmpty())
            return tr("a game is running: stop it first");
        pickProfile(id);
        return QString();
    };
    parts.uiInFront = [this] {
        return m_sessions->sessions().isEmpty() || (m_window && m_window->isActive());
    };
    parts.uiKey = [this](int key) {
        if (!m_window)
            return;
        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
        QGuiApplication::sendEvent(m_window, &press);
        QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
        QGuiApplication::sendEvent(m_window, &release);
    };
    parts.home = [this] { onHome(); };
    parts.starting = [this]() -> QJsonObject {
        if (m_starting.isEmpty())
            return {};
        return {{QStringLiteral("folder"), m_starting},
                {QStringLiteral("title"), startingTitle()},
                {QStringLiteral("status"), m_status},
                {QStringLiteral("progress"), m_progress}};
    };
    m_bridge = new FrontBridge(std::move(parts), this);
    connect(this, &Kiosk::startingChanged, m_bridge, &FrontBridge::changed);
    connect(this, &Kiosk::statusChanged, m_bridge, &FrontBridge::changed);
    connect(this, &Kiosk::profilesChanged, m_bridge, &FrontBridge::changed);
    QString e;
    if (!m_bridge->listen(&e))
        std::fprintf(stderr, "trebucket: kiosk: no requests from trebucket serve here: %s\n", qPrintable(e));
}

void Kiosk::syncFinished(const SyncReport &r)
{
    if (!r.enabled)
        return;
    m_syncStatus = tr("Synced at %1: %2").arg(QLocale().toString(QTime::currentTime(), QLocale::ShortFormat), r.summary());
    if (!r.errors.isEmpty())
        Q_EMIT notify(tr("Syncing the local copy: %1").arg(r.errors.first()), true);
    const bool onlineChanged = !r.configOnline != m_configOffline || int(r.offlineGames.size()) != m_offlineGames;
    setOffline(!r.configOnline, int(r.offlineGames.size()));
    Q_EMIT offlineChanged();
    if (configDir() != m_configDir || onlineChanged || r.changedShare() || r.removed > 0) {
        m_configDir = configDir();
        reload();
    }
}

void Kiosk::setOffline(bool configOffline, int offlineGames)
{
    m_configOffline = configOffline;
    m_offlineGames = offlineGames;
    QStringList parts;
    if (configOffline)
        parts << tr("Offline: playing from the local copy");
    else if (offlineGames > 0)
        parts << tr("%n game(s) offline", nullptr, offlineGames);
    if (localCopyEnabled())
        if (const int n = int(LocalCopy::conflicts().size()); n > 0)
            parts << tr("%n sync conflict(s)", nullptr, n);
    const QString notice = parts.join(QLatin1String("  ·  "));
    if (notice != m_offlineNotice) {
        m_offlineNotice = notice;
        Q_EMIT offlineChanged();
    }
}

bool Kiosk::show(QQmlApplicationEngine *engine, bool windowed, QString *err)
{
    QStringList problems;
    connect(engine, &QQmlApplicationEngine::warnings, this, [&problems](const QList<QQmlError> &warnings) {
        for (const QQmlError &w : warnings)
            problems << w.toString();
    });
    engine->rootContext()->setContextProperty(QStringLiteral("kiosk"), this);
    engine->load(QUrl(QStringLiteral("qrc:/kiosk/Main.qml")));
    disconnect(engine, &QQmlApplicationEngine::warnings, this, nullptr);
    m_window = engine->rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow *>(engine->rootObjects().first());
    // Mapped keys go to whatever has the focus: none while the kiosk has it.
    if (m_window)
        connect(m_window, &QWindow::activeChanged, this, [this] {
            if (m_bridge)
                m_bridge->changed();
            pausePadMapping(m_window->isActive());
            // Back from a game: without pactl nothing reports what changed.
            if (m_window->isActive() && m_audio->tool() == AudioOutputs::PwDump)
                m_audio->refresh();
        });
    if (!m_window) {
        if (err)
            *err = QStringLiteral("cannot load the kiosk page: %1")
                       .arg(problems.isEmpty() ? QStringLiteral("unknown error") : problems.join(QLatin1String("; ")));
        return false;
    }
    m_pad->setTarget(m_window);
    m_engine = engine;
    m_windowed = windowed;
    if (windowed) {
        m_window->resize(1280, 720);
        m_window->show();
    } else {
        m_window->showFullScreen();
        // Keyboard only: no pointer over the tiles.
        QGuiApplication::setOverrideCursor(Qt::BlankCursor);
    }
    startVolumeKeys();
    return true;
}

QObject *Kiosk::volume() const
{
    return m_volume;
}

QObject *Kiosk::audio() const
{
    return m_audio;
}

QString Kiosk::volumeKeys() const
{
    return m_volumeKeys->mode();
}

void Kiosk::startVolumeKeys()
{
    const QString platform = QGuiApplication::platformName();
    if (platform != QLatin1String("xcb") && !platform.startsWith(QLatin1String("wayland")))
        return;
    // Said once, when it is known (the portal answers later).
    auto said = std::make_shared<bool>(false);
    auto tell = [this, said] {
        if (*said || m_volumeKeys->problem().isEmpty())
            return;
        *said = true;
        if (m_volumeKeys->mode().isEmpty())
            std::fprintf(stderr, "trebucket: kiosk: Ctrl+Alt+Up/Down/M work only while the kiosk is in front: %s\n",
                         qPrintable(m_volumeKeys->problem()));
        else
            std::fprintf(stderr, "trebucket: kiosk: %s\n", qPrintable(m_volumeKeys->problem()));
    };
    connect(m_volumeKeys, &VolumeKeys::modeChanged, this, tell);
    m_volumeKeys->start();
    tell();
}

void Kiosk::makeVolumeOverlay()
{
    if (!m_overlayTried && m_engine) {
        m_overlayTried = true;
        QString why;
        m_volumeOverlay = createVolumeOverlay(m_engine, &why);
        if (!m_volumeOverlay)
            std::fprintf(stderr, "trebucket: kiosk: no volume bar over games: %s\n", qPrintable(why));
    }
}

void Kiosk::showVolumeOverlay()
{
    makeVolumeOverlay();
    if (!m_volumeOverlay) {
        Q_EMIT volumeShown();
        return;
    }
    if (!m_volumeOverlay->isVisible())
        placeVolumeOverlay(m_volumeOverlay, m_window);
    QMetaObject::invokeMethod(m_volumeOverlay, "flash");
    // X11: over whatever came up since.
    m_volumeOverlay->raise();
}

QQuickWindow *Kiosk::window() const
{
    return m_window;
}

QVariantMap Kiosk::padLabels() const
{
#ifdef TREBUCKET_HAVE_SDL
    if (m_sdl)
        return m_sdl->labels();
#endif
    return {};
}

bool Kiosk::startGamepads(QString *err)
{
#ifdef TREBUCKET_HAVE_SDL
    if (m_sdl)
        return true;
    auto *sdl = new SdlPad(m_pad, this);
    if (!sdl->start(err)) {
        delete sdl;
        return false;
    }
    m_sdl = sdl;
    connect(m_sdl, &SdlPad::labelsChanged, this, &Kiosk::padChanged);
    connect(m_sdl, &SdlPad::padsChanged, this, &Kiosk::padsChanged);
    connect(m_sdl, &SdlPad::pressed, this, &Kiosk::padPressed);
    m_sdl->setWindow(m_window);
    Q_EMIT padChanged();
    return true;
#else
    if (err)
        *err = QStringLiteral("built without gamepad support (TREBUCKET_SDL)");
    return false;
#endif
}

// The PS button: the game is the one running (the last one listed, if
// several), else the one being started.
void Kiosk::onHome()
{
    QString folder, title;
    for (const SessionInfo &s : m_sessions->sessions()) {
        folder = s.gameFolder;
        title = s.title;
    }
    if (folder.isEmpty())
        folder = m_starting;
    if (folder.isEmpty()) {
        if (m_window && m_window->isActive())
            Q_EMIT notify(tr("No game is running"), false);
        return;
    }
    if (const QString t = m_games->titleOf(folder); !t.isEmpty())
        title = t;
    const bool fromGame = m_window && !m_window->isActive();
    // Typed while the game still has the focus.
    if (fromGame)
        if (const auto s = m_sessions->sessionFor(folder))
            m_gameKeys->pause(*s);
    pausePadMapping(true);
    bringBack();
    Q_EMIT gameMenuAsked(folder, title, fromGame);
}

QVariantList Kiosk::pads() const
{
    QVariantList list = m_testPads;
#ifdef TREBUCKET_HAVE_SDL
    if (m_sdl && !m_useTestPads)
        list = m_sdl->pads();
#endif
    const Profiles all = Profiles::loadOrEmpty();
    for (QVariant &x : list) {
        QVariantMap p = x.toMap();
        const Profile *owner = tb::padOwner(all, p.value(QStringLiteral("key")).toString());
        p.insert(QStringLiteral("owner"), owner ? owner->id : QString());
        p.insert(QStringLiteral("ownerName"), owner ? owner->displayName() : QString());
        x = p;
    }
    return list;
}

void Kiosk::setPadsForTest(const QVariantList &pads)
{
    m_useTestPads = true;
    m_testPads = pads;
    Q_EMIT padsChanged();
}

void Kiosk::setBluetoothBusForTest(const QString &address)
{
    m_bluetooth->setBusAddress(address);
}

QObject *Kiosk::bluetooth() const
{
    return m_bluetooth;
}

void Kiosk::setNetworkForTest(const QString &address, std::function<KernelNet()> kernel)
{
    m_network->setBusAddress(address);
    m_network->setKernelSource(std::move(kernel));
}

QObject *Kiosk::network() const
{
    return m_network;
}

void Kiosk::setPadsToDialog(bool on)
{
#ifdef TREBUCKET_HAVE_SDL
    if (m_sdl)
        m_sdl->setRaw(on);
#else
    Q_UNUSED(on);
#endif
}

QString Kiosk::padOwner(const QString &key) const
{
    const Profiles all = Profiles::loadOrEmpty();
    const Profile *owner = tb::padOwner(all, key);
    return owner ? owner->id : QString();
}

QString Kiosk::assignPad(const QString &key, const QString &profile)
{
    const QString why = usePadFor(key, profile);
    Q_EMIT padsChanged();
    return why;
}

QVariantList Kiosk::padMoves(const QString &folder) const
{
    QVariantList out;
#ifdef TREBUCKET_HAVE_SDL
    const QString key = m_sdl ? m_sdl->homePad() : QString();
#else
    const QString key;
#endif
    if (key.isEmpty())
        return out;
    for (const SessionInfo &s : m_sessions->sessions()) {
        if (s.gameFolder != folder)
            continue;
        int number = 0;
        for (const Player &p : readPlayers(s.playersFile)) {
            ++number;
            if (!p.pads.contains(key))
                out << QVariantMap{{QStringLiteral("profile"), p.profile}, {QStringLiteral("name"), p.name},
                                   {QStringLiteral("player"), number}};
        }
    }
    return out;
}

QString Kiosk::movePad(const QString &profile)
{
#ifdef TREBUCKET_HAVE_SDL
    if (m_sdl && !m_sdl->homePad().isEmpty())
        return assignPad(m_sdl->homePad(), profile);
#else
    Q_UNUSED(profile);
#endif
    return tr("No gamepad pressed that");
}

void Kiosk::resumeGame()
{
    if (!m_window || m_sessions->sessions().isEmpty())
        return;
    m_window->showMinimized();
    // The one the PS menu was for (onHome()).
    const SessionInfo s = m_sessions->sessions().last();
    if (m_gameKeys->isPaused(s.pid))
        whenGameHasFocus([this, folder = s.gameFolder] {
            if (const auto now = m_sessions->sessionFor(folder))
                m_gameKeys->resume(*now);
        });
}

void Kiosk::whenGameHasFocus(std::function<void()> f)
{
    // Up to 2 s for the window manager, then a moment for the game.
    const int wait = ++m_focusWaits;
    auto tries = std::make_shared<int>(20);
    auto poll = std::make_shared<std::function<void()>>();
    // Weak: a function that holds itself is never freed. The timer's copy
    // keeps it alive while it is still needed.
    *poll = [this, f, wait, tries, weak = std::weak_ptr(poll)] {
        if (wait != m_focusWaits)   // another one since
            return;
        if (m_window && m_window->isActive() && --*tries > 0) {
            if (const auto again = weak.lock())
                QTimer::singleShot(100, this, [again] { (*again)(); });
            return;
        }
        QTimer::singleShot(300, this, [this, f, wait] {
            if (wait == m_focusWaits && !(m_window && m_window->isActive() && m_window->visibility() != QWindow::Minimized))
                f();
        });
    };
    QTimer::singleShot(100, this, [poll] { (*poll)(); });
}

bool Kiosk::hasSaveStates(const QString &folder) const
{
    const auto s = m_sessions->sessionFor(folder);
    return s && GameKeys::controlsOf(*s).hasStates();
}

QVariantMap Kiosk::stateSlots(const QString &folder)
{
    const auto s = m_sessions->sessionFor(folder);
    return s ? m_gameKeys->slotList(*s) : QVariantMap();
}

void Kiosk::saveState(const QString &folder, int slot)
{
    if (!m_window || !m_sessions->sessionFor(folder))
        return;
    m_window->showMinimized();
    whenGameHasFocus([this, folder, slot] {
        if (const auto s = m_sessions->sessionFor(folder))
            m_gameKeys->act(*s, true, slot);
    });
}

void Kiosk::loadState(const QString &folder, int slot)
{
    if (!m_window || !m_sessions->sessionFor(folder))
        return;
    m_window->showMinimized();
    whenGameHasFocus([this, folder, slot] {
        if (const auto s = m_sessions->sessionFor(folder))
            m_gameKeys->act(*s, false, slot);
    });
}

void Kiosk::sayOverGame(const QString &text, bool error)
{
    if (m_window && m_window->isActive()) {
        Q_EMIT notify(text, error);
        return;
    }
    makeVolumeOverlay();
    if (!m_volumeOverlay) {
        Q_EMIT notify(text, error);
        return;
    }
    if (!m_volumeOverlay->isVisible())
        placeVolumeOverlay(m_volumeOverlay, m_window);
    QMetaObject::invokeMethod(m_volumeOverlay, "say", Q_ARG(QVariant, text), Q_ARG(QVariant, error));
    m_volumeOverlay->raise();
}

void Kiosk::pausePadMapping(bool pause)
{
    for (const SessionInfo &s : m_sessions->sessions())
        if (isPadHelper(s.padHelper))
            ::kill(pid_t(s.padHelper), pause ? SIGUSR1 : SIGUSR2);
}

QString Kiosk::startingTitle() const
{
    return m_games->titleOf(m_starting);
}

QStringList Kiosk::missingSources(const QString &folder, const QString &version) const
{
    const Game g = Game::load(folder);
    if (g.missing || !g.loadError.isEmpty())
        return {};
    const auto v = g.version(version.isEmpty() ? g.defaultVersionId() : version);
    return v ? missingSourcesForLaunch(g, *v) : QStringList();
}

void Kiosk::play(const QString &folder, const QString &version)
{
    // Already running: back to it.
    for (const SessionInfo &s : m_sessions->sessions())
        if (s.gameFolder == folder) {
            resumeGame();
            return;
        }
    if (!m_starting.isEmpty()) {
        Q_EMIT notify(tr("%1 is still starting").arg(startingTitle()), false);
        return;
    }
    if (!m_checking.isEmpty())
        return;
    // Asked before anything is fetched: a split game needs its players.
    m_playersFor.clear();
    m_players.clear();
    const Game whole = Game::load(folder);
    if (const std::optional<Version> v = whole.version(version.isEmpty() ? whole.defaultVersionId() : version);
        v && !m_profiles.isEmpty() && !pads().isEmpty()) {
        if (const Multiplayer m = multiplayerOf(whole.doc, v->id); m.split()) {
            Q_EMIT whoPlays(folder, v->id, whole.title(), m.maxPlayers);
            return;
        }
    }
    startPlaying(folder, version);
}

void Kiosk::playAlone(const QString &folder, const QString &version) { startPlaying(folder, version); }

void Kiosk::playTogether(const QString &folder, const QString &version, const QVariantList &players)
{
    QStringList ids;
    for (const QVariant &x : players) {
        const QVariantMap p = x.toMap();
        ids << p.value(QStringLiteral("profile")).toString();
        for (const QString &key : p.value(QStringLiteral("pads")).toStringList()) {
            if (const QString why = usePadFor(key, ids.last()); !why.isEmpty()) {
                Q_EMIT notify(why, true);
                return;
            }
        }
    }
    Q_EMIT padsChanged();
    m_playersFor = folder;
    m_players = ids;
    startPlaying(folder, version);
}

void Kiosk::startPlaying(const QString &folder, const QString &version)
{
    const Game g = isRemoteMirror(folder) ? Game::load(folder) : Game();
    if (g.id().isEmpty()) {
        launch(folder, version);
        return;
    }
    m_checking = folder;
    const QString title = g.title();
    Q_EMIT notify(tr("%1: asking the server for changes…").arg(title), false);
    // Not answering in time is no reason not to play: the session says so.
    runRemoteJob(this, {QStringLiteral("update"), g.id() + QLatin1Char(':') + version, QStringLiteral("--check")}, {},
                 15000, [this, folder, version, title](const RemoteJobResult &r) {
                     m_checking.clear();
                     const QJsonObject o = r.out.toObject();
                     if (!r.ok || !o.value(QLatin1String("updateAvailable")).toBool()) {
                         launch(folder, version);
                         return;
                     }
                     const int files = o.value(QLatin1String("files")).toInt();
                     const QString detail =
                         files > 0 ? tr("%n file(s) to download, %1.", nullptr, files)
                                         .arg(QLocale().formattedDataSize(o.value(QLatin1String("bytes")).toInteger()))
                                   : tr("Files were removed on the server.");
                     Q_EMIT updateAvailable(folder, version, title, detail);
                 });
}

void Kiosk::launch(const QString &folder, const QString &version, bool update)
{
    if (const QString why = launchFor(folder, version, update, QString()); !why.isEmpty())
        Q_EMIT notify(why, m_starting.isEmpty());
}

QString Kiosk::launchFor(const QString &folder, const QString &version, bool update, const QString &profile)
{
    if (!m_starting.isEmpty())
        return tr("%1 is still starting").arg(startingTitle());
    for (const SessionInfo &s : m_sessions->sessions())
        if (s.gameFolder == folder)
            return tr("%1 is running already").arg(s.title.isEmpty() ? QFileInfo(folder).fileName() : s.title);
    QString err;
    const QStringList players = m_playersFor == folder ? m_players : QStringList();
    m_playersFor.clear();
    m_players.clear();
    // The chosen output again, if something took the default (forceSink);
    // the game's sound follows the default when it moves.
    m_audio->refresh();
    if (!m_sessions->launch(folder, version, &err, nullptr, profile, update, players))
        return err;
    setStarting(folder);
    setStatus(QString(), -1);
    return QString();
}

void Kiosk::stop(const QString &folder)
{
    ++m_focusWaits;   // nothing typed into it now
    if (const auto s = m_sessions->sessionFor(folder))
        m_gameKeys->forget(s->pid);
    // The quit keys go to the focused window: the game's, not ours.
    if (const auto s = m_sessions->sessionFor(folder); s && s->quitKeys && m_window
        && m_window->visibility() != QWindow::Minimized)
        m_window->showMinimized();
    QString err;
    if (!m_sessions->stop(folder, &err))
        Q_EMIT notify(err, true);
}

QVariantList Kiosk::discChoices(const QString &folder) const
{
    QVariantList out;
    const auto s = m_sessions->sessionFor(folder);
    const auto discs = s ? sessionDiscs(*s) : std::nullopt;
    if (!discs || !discs->changeable)
        return out;
    const bool several = discs->drives.size() > 1;
    for (const SessionDrive &d : discs->drives) {
        const QString in = several ? tr(" in %1:").arg(d.letter.toUpper()) : QString();
        for (int i : d.discs)
            out << QVariantMap{{QStringLiteral("label"), tr("Disc %1: %2%3").arg(i + 1).arg(discs->names.at(i), in)},
                               {QStringLiteral("drive"), d.letter},
                               {QStringLiteral("target"), QString::number(i + 1)},
                               {QStringLiteral("inserted"), i == d.inserted}};
        if (d.inserted != -1)
            out << QVariantMap{{QStringLiteral("label"), several ? tr("Eject %1:").arg(d.letter.toUpper()) : tr("Eject")},
                               {QStringLiteral("drive"), d.letter},
                               {QStringLiteral("target"), QStringLiteral("eject")},
                               {QStringLiteral("inserted"), false}};
    }
    return out;
}

void Kiosk::changeDisc(const QString &folder, const QString &drive, const QString &target)
{
    QString err;
    if (!m_sessions->changeDisc(folder, drive, target, &err))
        Q_EMIT notify(err, true);
}

void Kiosk::reload()
{
    refreshProfiles();
    Q_EMIT gamesNetworkChanged();   // maybe changed elsewhere
    QStringList skipped;
    QString err;
    if (!m_games->reload(&skipped, &err)) {
        Q_EMIT notify(err, true);
        return;
    }
    m_games->setSessions(m_sessions->sessions(), m_sessions->busyFolders());
    if (!skipped.isEmpty())
        Q_EMIT notify(tr("%n game(s) left out: %1", nullptr, int(skipped.size())).arg(skipped.join(QLatin1String("; "))), true);
}

void Kiosk::refreshProfiles()
{
    const Profiles all = Profiles::loadOrEmpty();
    const ProfileState st = profileState();
    m_profiles.clear();
    m_profileName.clear();
    for (const Profile &p : all.list) {
        m_profiles << QVariantMap{{QStringLiteral("id"), p.id}, {QStringLiteral("name"), p.displayName()}};
        if (p.id == st.id)
            m_profileName = p.displayName();
    }
    m_profile = st.id;
    m_needsProfile = st.needsPick() || !st.error.isEmpty();
    const Profile *me = all.find(st.id);
    m_canManageProfiles = all.list.isEmpty() || (me && me->admin);
    loadPrefs();
    Q_EMIT profilesChanged();
    if (!st.error.isEmpty())
        Q_EMIT notify(st.error, true);
}

void Kiosk::pickProfile(const QString &id)
{
    if (id.isEmpty() || (id == m_profile && !m_needsProfile))
        return;
    qunsetenv("TREBUCKET_PROFILE");   // a --profile given to the kiosk counts until the first pick
    setLocalProfile(id);
    reload();
}

void Kiosk::quit()
{
    QGuiApplication::quit();
}

void Kiosk::onEvent(const QString &folder, const QJsonObject &ev)
{
    const QString type = ev.value(QLatin1String("event")).toString();
    // Launches handed over by the CLI show the same progress as our own.
    if ((type == QLatin1String("status") || type == QLatin1String("progress")) && m_starting.isEmpty()
        && m_games->indexOf(folder) >= 0)
        setStarting(folder);
    if (folder != m_starting)
        return;
    if (type == QLatin1String("status")) {
        setStatus(ev.value(QLatin1String("message")).toString(), -1);
    } else if (type == QLatin1String("progress")) {
        const double total = ev.value(QLatin1String("total")).toDouble();
        const double done = ev.value(QLatin1String("done")).toDouble();
        setStatus(m_status, total > 0 ? done / total : -1);
    } else if (type == QLatin1String("running")) {
        setStarting(QString());
        setStatus(QString(), -1);
    }
}

void Kiosk::onEnded(const QString &folder, const QJsonObject &report)
{
    if (folder == m_starting) {
        setStarting(QString());
        setStatus(QString(), -1);
    }
    m_games->reloadStats(folder);
    const QString title = m_games->titleOf(folder);
    const bool ok = report.value(QLatin1String("ok")).toBool();
    if (!ok) {
        QString msg = report.value(QLatin1String("message")).toString();
        if (msg.isEmpty())
            msg = report.value(QLatin1String("error")).toString();
        Q_EMIT notify(title.isEmpty() ? msg : tr("%1: %2").arg(title, msg), true);
    } else if (report.value(QLatin1String("stopped")).toBool()) {
        Q_EMIT notify(tr("%1 stopped").arg(title), false);
    } else if (report.value(QLatin1String("started")).toBool()) {
        const QString d = formatDuration(report.value(QLatin1String("playSeconds")).toInteger());
        Q_EMIT notify(d.isEmpty() ? tr("%1 ended").arg(title) : tr("%1 ended after %2").arg(title, d), false);
    }
    bringBack();
    Q_EMIT gameEnded(folder, ok);
}

void Kiosk::setStarting(const QString &folder)
{
    if (folder == m_starting)
        return;
    m_starting = folder;
    Q_EMIT startingChanged();
}

void Kiosk::setStatus(const QString &s, double progress)
{
    if (s == m_status && progress == m_progress)
        return;
    m_status = s;
    m_progress = progress;
    Q_EMIT statusChanged();
}

// Back in front once the game is gone, or over it for the PS button. Under
// X11 window managers honour raise(); a Wayland compositor keeps focus on the
// game without an activation token, and cannot be asked to unminimize, so the
// compositor is asked directly too (activate.h). Putting the display back if
// a game's mode was not restored (see core/display.h) would go here.
void Kiosk::bringBack()
{
    if (!m_window)
        return;
    if (m_window->visibility() == QWindow::Minimized) {
        if (m_windowed)
            m_window->showNormal();
        else
            m_window->showFullScreen();
    }
    m_window->raise();
    m_window->requestActivate();
    compositorActivate();
}

int runKiosk(int argc, char **argv)
{
    // argv[1] is "kiosk".
    bool windowed = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--windowed") == 0) {
            windowed = true;
        } else {
            std::fprintf(stderr, "trebucket: kiosk: unknown option '%s'; see: trebucket help kiosk\n", argv[i]);
            return 2;
        }
    }

    QGuiApplication app(argc, argv);
    QGuiApplication::setOrganizationName(QStringLiteral("trebucket"));
    QGuiApplication::setApplicationName(QStringLiteral("trebucket"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("trebucket"));
    QGuiApplication::setApplicationVersion(QStringLiteral(TREBUCKET_VERSION));
    QGuiApplication::setDesktopFileName(QStringLiteral("trebucket"));

    Kiosk kiosk;
    QString err, listenErr;
    if (!kiosk.init(&err, &listenErr)) {
        std::fprintf(stderr, "trebucket: %s\n", qPrintable(err));
        return 1;
    }
    QQmlApplicationEngine engine;
    if (!kiosk.show(&engine, windowed, &err)) {
        std::fprintf(stderr, "trebucket: %s\n", qPrintable(err));
        return 1;
    }
    if (!listenErr.isEmpty())
        QTimer::singleShot(0, &kiosk, [&kiosk, listenErr] {
            Q_EMIT kiosk.notify(QObject::tr("Launches from the command line do not come here: %1").arg(listenErr), true);
        });
    if (!kiosk.startGamepads(&err))
        std::fprintf(stderr, "trebucket: kiosk: no gamepads: %s\n", qPrintable(err));
    onQuitSignals(&kiosk, [] { QGuiApplication::quit(); });
    return app.exec();
}

} // namespace tb
