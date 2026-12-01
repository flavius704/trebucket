// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <optional>

#include <QString>
#include <QStringList>
#include <QVariant>
#include <QMap>

namespace tb {

// Launcher-wide settings, INI files. Works without a QCoreApplication (the
// supervisor has none). All settings are in one file, configDir()/
// trebucket.conf, next to library.json: window layout, logs, runners, the
// work root, MCP. The file in the default dir,
// $XDG_CONFIG_HOME/trebucket/trebucket.conf (localSettingsFile), is that
// file while the default dir is used; once another config dir is set it
// holds only the config/dir pointer to it, this machine's profile choice,
// the settings of `trebucket serve` (serve/*) and the kiosk's sound output
// (audio/*, kiosk/audiooutputs.h), which belong to the machine and not to a
// config folder several machines share.
QString localSettingsFile();
QString settingsFile();                         // configDir()/trebucket.conf
bool isPointerKey(const QString &key);          // config/*, serve/*, security/*, audio/*: only in localSettingsFile()
QString settingsFileFor(const QString &key);
QVariant setting(const QString &key, const QVariant &def = QVariant());
void setSetting(const QString &key, const QVariant &value);

int logsToKeep();              // logs/keep, default 20
QString globalWorkRoot();      // archive/workRoot, default $XDG_CACHE_HOME/trebucket/run
bool relativeLibraryPaths();   // library/relativePaths, default false
// network/blockGames, default false: games start in a network namespace of
// their own with only loopback in it (process.h, SpawnSpec::noNetwork), so
// they reach neither the internet nor the LAN. trebucket itself keeps the
// network. Against telemetry and the like, not a sandbox: a game can still
// ask a program outside through a local socket (D-Bus, for one).
bool gamesNetworkBlocked();
// network/allowGameOverride, default false: with the block on, a game or
// version saying "network": true (or `launch --network=on`) still gets the
// network. A "network": false always applies. core/gamenetwork.h.
bool gamesMayLiftNetworkBlock();
// archive/buildExpiryDays: kept builds not launched for this many days are
// removed (0 = never, the default). An older config's
// archive/buildExpiryMonths (1, 3, 6 or 12) is read as days when the days
// key is not there.
constexpr int kMaxBuildExpiryDays = 3650;
int buildExpiryDays();
void setBuildExpiryDays(int days);   // also drops the months key
const QList<int> &buildExpiryChoices();   // the menus' choices, in days: never, 1 and 2 weeks, 1, 3, 6, 12 months
int monthsToDays(int months);
QString describeExpiry(int days);    // "never", "2 weeks", "1 month", "10 days"
// "14d", "2w", "3m", "1y", "never"; a bare number is months, as before.
std::optional<int> parseExpiry(const QString &text);

// Where configDir() came from: "env", "pointer" or "default".
QString configDirSource();

// Moves the library and the settings to dir (empty = back to the default
// dir). If dir already holds a trebucket config (library.json or a conf with
// settings) it is used as is when useExisting, replaced when replace, and an
// error otherwise. Else the current settings and library are copied there.
// Then the pointer is set (and the local file cut down to it) or removed.
// Fails when TREBUCKET_CONFIG_DIR is set, since the pointer would be ignored.
struct SwitchResult { bool ok = false; QString error; bool usedExisting = false; };
bool configDirHasConfig(const QString &dir);
SwitchResult switchConfigDir(const QString &dir, bool useExisting, bool replace);

// Runner names map to binaries (runners/<name>).
QMap<QString, QString> runners();
QString runner(const QString &name);           // empty if not set
void setRunner(const QString &name, const QString &path);   // empty path removes

// Outside programs that unpack a layer file by its extension
// (extractors/<ext>, ext lower case without the dot, may hold dots: tar.xz):
// the command, with {in} the file and {out} the empty folder it fills.
// A layer's own `extractor` wins over these.
QMap<QString, QStringList> extractors();
QStringList extractorFor(const QString &fileName);   // the longest matching extension; empty if none
void setExtractor(const QString &ext, const QStringList &command);   // empty command removes

// `trebucket serve` (serve/serve.h), this machine's own:
//  serve/http            the HTTP listener on (default off)
//  serve/listen          ADDR:PORT, default 127.0.0.1:7480
//  serve/key             the admin bearer key (MCP, the API)
//  serve/trustedProxies  addresses or CIDRs whose X-Forwarded-For is believed
//  serve/sessions        launch games here (default on)
// Until serve/* is set, mcp/key, mcp/listen and mcp/serveInGui of the
// config folder are read (where the window's MCP server kept them).
struct ServeSettings {
    bool http = false;
    QString listen;
    QString key;
    QString haKey;                              // Home Assistant's: /api/v1/control and reading
    QStringList trustedProxies;
    bool sessions = true;
    int tokenDays = 0;                          // sign-in tokens live this long; 0 = for ever
    bool operator==(const ServeSettings &) const = default;
};
ServeSettings serveSettings();
QString serveKey();
QString generateServeKey();                     // stores and returns a new key
QString generateServeHaKey();                   // the same for serve/haKey
// The secret sign-in tokens are signed with (serve/tokenSecret), made on
// first use. Removing it signs every client out.
QString serveTokenSecret();
QString serveListen();
QString defaultServeListen();                   // 127.0.0.1:7480
void setServeSetting(const QString &name, const QVariant &value);   // serve/<name>; invalid removes
constexpr int kMaxTokenDays = 3650;

// security/codeExecution in localSettingsFile(): allow (the default) or
// forbid. Forbidden, this machine starts nothing but trebucket itself: no
// game, no hook, no runner, and what the network can change is narrowed so it
// cannot get that back. There is deliberately no way to allow it again from
// inside trebucket: forbidCodeExecution() is one-way, lifting it means editing
// the file by hand. Read afresh every time, so that a running server notices;
// anything but a plain "allow", or a file that cannot be read, forbids.
bool codeExecutionAllowed();
QString codeExecutionSetting();                 // "allow" or "forbid", as it stands
QString codeExecutionRefusal();                 // the error to show: says which file to edit
bool forbidCodeExecution(QString *err = nullptr);

} // namespace tb
