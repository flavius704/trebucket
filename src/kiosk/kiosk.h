// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

class QQmlApplicationEngine;
class QQuickWindow;
class QTimer;

namespace tb {

class Bluetooth;
class Network;
struct KernelNet;
class GameFilter;
class GameKeys;
class GameList;
class PadInput;
class FrontBridge;
class Power;
class ProjectileJob;
class SdlPad;
class SessionManager;
struct SyncReport;
class SyncRunner;
class AudioOutputs;
class Volume;
class VolumeKeys;

// `trebucket kiosk`: a full-screen Qt Quick front end for a TV, driven by
// the keyboard or a gamepad (padinput.h, read by SDL3). It is an ordinary X11 or Wayland
// client; the session around it (a window manager set up for it, or a full
// desktop) is the user's. Returns the process exit code.
int runKiosk(int argc, char **argv);

// What QML sees as `kiosk`.
class Kiosk : public QObject {
    Q_OBJECT
    Q_PROPERTY(QObject *games READ games CONSTANT)
    // The pads connected: {key, name}, and whose: owner (a profile id, or
    // empty) and ownerName.
    Q_PROPERTY(QVariantList pads READ pads NOTIFY padsChanged)
    // The game this kiosk is starting (until its "running" event), or empty.
    Q_PROPERTY(QString startingFolder READ startingFolder NOTIFY startingChanged)
    Q_PROPERTY(QString startingTitle READ startingTitle NOTIFY startingChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    // 0..1 while extracting or hashing, -1 when unknown.
    Q_PROPERTY(double progress READ progress NOTIFY statusChanged)
    // Profiles ({id, name} each), empty without profiles.json; the one
    // playing here (empty: nobody picked yet, so nothing starts).
    Q_PROPERTY(QVariantList profiles READ profiles NOTIFY profilesChanged)
    Q_PROPERTY(QString profile READ profile NOTIFY profilesChanged)
    Q_PROPERTY(QString profileName READ profileName NOTIFY profilesChanged)
    Q_PROPERTY(bool needsProfile READ needsProfile NOTIFY profilesChanged)
    // With a shared config folder (core/localcopy.h): what cannot be reached
    // and the sync conflicts waiting for someone at the window or the CLI,
    // empty when all is well. Synced in the background every minute.
    Q_PROPERTY(QString offlineNotice READ offlineNotice NOTIFY offlineChanged)
    // What the connected gamepad calls its buttons (see SdlPad::labels()),
    // empty without one: the hints then name keys.
    Q_PROPERTY(QVariantMap padLabels READ padLabels NOTIFY padChanged)
    // The games the grid shows (gamefilter.h): a section of the side menu,
    // sorted as the preferences say.
    Q_PROPERTY(QObject *filter READ filter CONSTANT)
    // The preferences of whoever plays (kioskprefs.h, without favourites):
    // columns, sort, titles, hideUnplayable, clock.
    Q_PROPERTY(QVariantMap prefs READ prefs NOTIFY prefsChanged)
    // Profiles can be added, renamed and removed here: there are none yet,
    // or the one playing is an admin.
    Q_PROPERTY(bool canManageProfiles READ canManageProfiles NOTIFY profilesChanged)
    // Built with the PDF viewer (Qt PDF).
    Q_PROPERTY(bool canShowPdf READ canShowPdf CONSTANT)
    // What logind lets this seat do: {suspend, reboot, poweroff} → bool.
    Q_PROPERTY(QVariantMap powerActions READ powerActions NOTIFY powerActionsChanged)
    Q_PROPERTY(QString version READ version CONSTANT)
    // security/codeExecution (core/settings.h).
    Q_PROPERTY(bool codeExecutionAllowed READ codeExecutionAllowed NOTIFY codeExecutionChanged)
    // network/blockGames (core/settings.h): games start cut off the network.
    Q_PROPERTY(bool gamesNetworkBlocked READ gamesNetworkBlocked NOTIFY gamesNetworkChanged)
    // network/allowGameOverride: "network": true in trebucket.json lifts the block.
    Q_PROPERTY(bool gamesMayLiftNetworkBlock READ gamesMayLiftNetworkBlock NOTIFY gamesNetworkChanged)
    // A local copy is set up (core/localcopy.h), and how its last sync went.
    Q_PROPERTY(bool syncEnabled READ syncEnabled NOTIFY offlineChanged)
    Q_PROPERTY(QString syncStatus READ syncStatus NOTIFY offlineChanged)
    // The setting library/gamesDir: where projectiles build.
    Q_PROPERTY(QString gamesFolder READ gamesFolder NOTIFY gamesFolderChanged)
    // The Settings → Bluetooth page (bluetooth.h): BlueZ on the system bus.
    Q_PROPERTY(QObject *bluetooth READ bluetooth CONSTANT)
    // The Settings → Network page (network.h): NetworkManager, iwd or the
    // kernel, read while the page shows.
    Q_PROPERTY(QObject *network READ network CONSTANT)
    // The default audio output's volume (volume.h): level, muted, up(),
    // down(), toggleMute().
    Q_PROPERTY(QObject *volume READ volume CONSTANT)
    // The sound outputs (audiooutputs.h): sinks, current, choose(), force.
    Q_PROPERTY(QObject *audio READ audio CONSTANT)
    // How Ctrl+Alt+Up/Down/M reach the kiosk while a game is in front
    // (volumekeys.h): "x11", "portal", "evdev" or "" (only while the kiosk
    // is). With "evdev" the window's own key events are a second copy.
    Q_PROPERTY(QString volumeKeys READ volumeKeys NOTIFY volumeKeysChanged)
public:
    explicit Kiosk(QObject *parent = nullptr);
    ~Kiosk() override;

    // Loads the library and listens for launches from the CLI. `listenErr`
    // gets why CLI launches do not come here (another window is open), if so.
    bool init(QString *err, QString *listenErr = nullptr);
    // Loads the QML and shows it full screen (or in a window).
    bool show(QQmlApplicationEngine *engine, bool windowed, QString *err);

    QObject *games() const;
    QVariantList pads() const;
    // Instead of the real pads, for tests.
    void setPadsForTest(const QVariantList &pads);
    // BlueZ on this D-Bus address instead of the system bus, for tests.
    // Before show().
    void setBluetoothBusForTest(const QString &address);
    QObject *bluetooth() const;
    // NetworkManager and iwd on this D-Bus address, the kernel's view from
    // `kernel`, for tests. Before show().
    void setNetworkForTest(const QString &address, std::function<KernelNet()> kernel);
    QObject *network() const;
    QObject *volume() const;
    Volume *volumeControl() const { return m_volume; }
    QObject *audio() const;
    AudioOutputs *audioOutputs() const { return m_audio; }
    QString volumeKeys() const;
    QString startingFolder() const { return m_starting; }
    QString startingTitle() const;
    QString status() const { return m_status; }
    double progress() const { return m_progress; }
    QVariantList profiles() const { return m_profiles; }
    QString profile() const { return m_profile; }
    QString profileName() const { return m_profileName; }
    bool needsProfile() const { return m_needsProfile; }
    QString offlineNotice() const { return m_offlineNotice; }
    QVariantMap padLabels() const;
    QObject *filter() const;
    QVariantMap prefs() const;
    bool canManageProfiles() const { return m_canManageProfiles; }
    bool canShowPdf() const;
    QVariantMap powerActions() const;
    QString version() const;
    bool syncEnabled() const;
    QString syncStatus() const { return m_syncStatus; }
    QString gamesFolder() const;
    QQuickWindow *window() const;
    PadInput *pad() const { return m_pad; }
    // Reads gamepads (needs TREBUCKET_SDL); false with why when it cannot.
    // Call after show().
    bool startGamepads(QString *err);
    SessionManager *sessions() const { return m_sessions; }
    // The trebucket that applies projectiles, if not this one (tests).
    void setProjectileProgram(const QString &program) { m_projectileProgram = program; }

    // The sources a launch would miss (the kept build is used as it is), for
    // a confirmation first; empty when nothing is missing.
    Q_INVOKABLE QStringList missingSources(const QString &folder, const QString &version) const;
    Q_INVOKABLE void launch(const QString &folder, const QString &version, bool update = false);
    // What Enter does: a remote game asks its server for changes first, and
    // with an update there, updateAvailable() lets the page ask; anything
    // else (or no answer in time) launches.
    Q_INVOKABLE void play(const QString &folder, const QString &version);
    // After whoPlays(): the players ([{profile: id, pads: [key]}], whose pads
    // are theirs from now on) or nobody but whoever picks up a pad.
    Q_INVOKABLE void playTogether(const QString &folder, const QString &version, const QVariantList &players);
    Q_INVOKABLE void playAlone(const QString &folder, const QString &version);
    // Sends the pads' presses to padPressed() instead of the page.
    Q_INVOKABLE void setPadsToDialog(bool on);
    // Whose this pad is: a profile id, or empty.
    Q_INVOKABLE QString padOwner(const QString &key) const;
    // Gives a pad to a profile, for good, and in a game that is running;
    // empty `profile`: to nobody. Returns why not, or empty.
    Q_INVOKABLE QString assignPad(const QString &key, const QString &profile);
    // What the PS menu of this game offers the pad that pressed PS: the
    // players it does not play for, [{profile, name, player}]; empty unless
    // the game is split.
    Q_INVOKABLE QVariantList padMoves(const QString &folder) const;
    // ... and takes that pad to `profile`.
    Q_INVOKABLE QString movePad(const QString &profile);
    Q_INVOKABLE void stop(const QString &folder);
    // The running game's drives and discs, for the game menu:
    // [{label, drive, target, inserted}], the discs then Eject per drive;
    // empty when its discs cannot be changed from here.
    Q_INVOKABLE QVariantList discChoices(const QString &folder) const;
    // Changes the disc in the background; the result comes as notify().
    Q_INVOKABLE void changeDisc(const QString &folder, const QString &drive, const QString &target);
    Q_INVOKABLE void reload();
    // Gets out of the way of a running game again (after the PS button
    // brought the kiosk forward and the stop was not wanted), and unpauses
    // it if the PS button paused it (pauseKeys).
    Q_INVOKABLE void resumeGame();
    // Save states (core/savestates.h): whether the running game has them,
    // its slots ({slots: [{slot, used, when, time, image}], known}: known when
    // saveStates.files says where they are), and saving to or loading one:
    // back to the game, the keys typed, and for a save notify() or the
    // overlay saying how it went.
    Q_INVOKABLE bool hasSaveStates(const QString &folder) const;
    Q_INVOKABLE QVariantMap stateSlots(const QString &folder);
    Q_INVOKABLE void saveState(const QString &folder, int slot);
    Q_INVOKABLE void loadState(const QString &folder, int slot);
    GameKeys *gameKeys() const { return m_gameKeys; }
    // Stores who plays here (on this machine only) and reloads the play time.
    Q_INVOKABLE void pickProfile(const QString &id);
    Q_INVOKABLE void quit();

    // One preference of whoever plays (see prefs); false if not one.
    Q_INVOKABLE bool setPref(const QString &key, const QVariant &value);
    Q_INVOKABLE void toggleFavorite(const QString &folder);
    // What the details page shows beyond the row: {notes, markdown,
    // screenshots: [url], links: [{title, kind, index}], backdrop: url}.
    Q_INVOKABLE QVariantMap details(const QString &folder) const;
    // Gets link `index` of a game to a local file (extracting a packed one,
    // off this thread), then linkOpened(); notify() with why if it cannot.
    Q_INVOKABLE void openLink(const QString &folder, int index);
    // A text file's contents (doclinks.h: readTextDocument).
    Q_INVOKABLE QString readText(const QUrl &url) const;
    // Profile changes (core/profiles.h); each returns why not, or empty.
    Q_INVOKABLE QString addProfile(const QString &name);
    // Anyone may add a Local profile, a guest's: no password, no remote
    // access. Returns its id in `id`, or why not in `error`.
    Q_INVOKABLE QVariantMap addLocalProfile(const QString &name);
    Q_INVOKABLE QString renameProfile(const QString &id, const QString &name);
    Q_INVOKABLE QString removeProfile(const QString &id);
    // "suspend", "reboot" or "poweroff", through logind; refused while a
    // game runs.
    Q_INVOKABLE void power(const QString &action);
    // Syncs the local copy now.
    Q_INVOKABLE void syncNow();
    // One way, like everywhere: returns why not, or empty.
    Q_INVOKABLE QString forbidCodeExecution();
    bool codeExecutionAllowed() const;
    Q_INVOKABLE void setGamesNetworkBlocked(bool on);
    bool gamesNetworkBlocked() const;
    Q_INVOKABLE void setGamesMayLiftNetworkBlock(bool on);
    bool gamesMayLiftNetworkBlock() const;

    Q_INVOKABLE void setGamesFolder(const QString &path);
    // One folder for the file picker: {path, parent ("" at the top),
    // entries: [{name, path, dir}]}, folders first. mode: "file" (everything),
    // "projectile" (folders and packages) or "folder" (folders); no hidden
    // ones. An empty path is the home folder, one that is gone its nearest parent.
    Q_INVOKABLE QVariantMap browse(const QString &path, const QString &mode) const;
    // A projectile (shared/projectilejob.h): inspect, then start, with the
    // answers as the signals below ask for them.
    Q_INVOKABLE void projectileInspect(const QString &file);
    Q_INVOKABLE void projectileStart(const QString &file, const QString &collection, bool network);
    Q_INVOKABLE void projectileAnswer(bool yes);
    Q_INVOKABLE void projectileAnswerFile(const QString &path);
    Q_INVOKABLE void projectileCancel();

Q_SIGNALS:
    void startingChanged();
    void statusChanged();
    void profilesChanged();
    void offlineChanged();
    // A line for the toast at the bottom.
    void notify(const QString &text, bool error);
    void gameEnded(const QString &folder, bool ok);
    // A split game wants to know who plays: answer with playTogether() or
    // playAlone().
    void whoPlays(const QString &folder, const QString &version, const QString &title, int maxPlayers);
    void padsChanged();
    // A pad's press while setPadsToDialog(true): SdlPad::pressed().
    void padPressed(const QString &key, const QString &name, const QString &what);
    // A remote game's server has an update: `detail` says how much.
    void updateAvailable(const QString &folder, const QString &version, const QString &title, const QString &detail);
    // The PS button was pressed: offer to go back to this game, stop it or
    // stay. `fromGame`: the game was in front (resumeGame() goes back).
    void gameMenuAsked(const QString &folder, const QString &title, bool fromGame);
    // The volume changed while the kiosk is in front: show its bar (over a
    // game, the overlay window shows it).
    void volumeShown();
    void volumeKeysChanged();
    void padChanged();
    void prefsChanged();
    void powerActionsChanged();
    void codeExecutionChanged();
    void gamesNetworkChanged();
    // openLink() got there: `url` is the local file, `kind` as linkKind().
    void linkOpened(const QString &folder, int index, const QString &title, const QString &kind, const QUrl &url);
    void gamesFolderChanged();
    // `info`: {lines: what the box shows first, wantsNetwork}; or `error`.
    void projectileInspected(const QVariantMap &info, const QString &error);
    void projectileLine(const QString &text);
    // `fraction` 0..1, -1 when unknown.
    void projectileProgress(const QString &what, double fraction);
    void projectileAsked(const QString &kind, const QString &text);
    void projectileFileAsked(const QString &text);
    // dask(): answered with projectileAnswerFile() too.
    void projectileFolderAsked(const QString &text);
    // drives: [{device, name, note}]; answered with projectileAnswerFile().
    void projectileDiscAsked(const QString &text, const QVariantList &drives, const QString &media);
    // The lines that close the box.
    void projectileEnded(const QStringList &summary);

private:
    ProjectileJob *projectileJob();

    void onEvent(const QString &folder, const QJsonObject &ev);
    void onEnded(const QString &folder, const QJsonObject &report);
    void setStarting(const QString &folder);
    void setStatus(const QString &s, double progress);
    void bringBack();
    void startPlaying(const QString &folder, const QString &version);
    // Pauses (or resumes) the running games' gamepad mappings
    // (pad/helper.h): paused while the kiosk has the focus.
    void pausePadMapping(bool pause);
    void onHome();
    void refreshProfiles();
    void syncFinished(const SyncReport &r);
    void setOffline(bool configOffline, int offlineGames);
    void loadPrefs();
    // The volume bar over whatever is in front (a game): a window of its
    // own, made the first time.
    void showVolumeOverlay();
    void makeVolumeOverlay();   // the first time; null where it cannot be
    // A line over the game (the overlay), or the toast with the kiosk in front.
    void sayOverGame(const QString &text, bool error);
    // Runs `f` once the game has the focus, the kiosk gone (or after a while).
    void whenGameHasFocus(std::function<void()> f);
    void startVolumeKeys();
    void startBridge();
    // Starts a game for `profile` (empty: the one playing here); returns
    // why not, or empty.
    QString launchFor(const QString &folder, const QString &version, bool update, const QString &profile);

    GameList *m_games = nullptr;
    GameFilter *m_filter = nullptr;
    QVariantMap m_prefs;
    bool m_canManageProfiles = false;
    Power *m_powerCtl = nullptr;
    FrontBridge *m_bridge = nullptr;
    QString m_syncStatus;
    int m_opening = 0;   // links being extracted
    SessionManager *m_sessions = nullptr;
    QPointer<QQuickWindow> m_window;
    QString m_starting;
    QString m_status;
    double m_progress = -1;
    QVariantList m_profiles;
    QString m_profile, m_profileName;
    bool m_needsProfile = false;
    SyncRunner *m_sync = nullptr;
    QString m_configDir;
    QString m_offlineNotice;
    bool m_configOffline = false;
    int m_offlineGames = 0;
    QString m_checking;   // the remote game asked about, if any
    QString m_playersFor; // the game m_players are for, until it launches
    QStringList m_players;
    QVariantList m_testPads;
    bool m_useTestPads = false;
    PadInput *m_pad = nullptr;
    Bluetooth *m_bluetooth = nullptr;
    Network *m_network = nullptr;
    Volume *m_volume = nullptr;
    AudioOutputs *m_audio = nullptr;
    VolumeKeys *m_volumeKeys = nullptr;
    QQmlApplicationEngine *m_engine = nullptr;
    QPointer<QQuickWindow> m_volumeOverlay;
    GameKeys *m_gameKeys = nullptr;
    int m_focusWaits = 0;
    bool m_overlayTried = false;
    SdlPad *m_sdl = nullptr;
    bool m_windowed = false;
    ProjectileJob *m_projectile = nullptr;
    QString m_projectileProgram;
};

} // namespace tb
