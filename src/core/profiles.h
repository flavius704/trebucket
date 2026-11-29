// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

namespace tb {

class Game;
struct Version;

// Profiles: the people who share one library. configDir()/profiles.json
// lists them; without it (or with none in it) trebucket has no profiles and
// works as before. With profiles:
//  - archive-mode data dirs, play-time stats and screenshots are kept per
//    profile (data/<version>/<profile>/, stats.<profile>.json,
//    Screenshots/<profile>/);
//  - the run lock is per game and profile, so two profiles can play one game
//    on two machines at once; one machine runs one session of a game.
// Which profile this machine uses is a local choice (config/profile in
// localSettingsFile(), never in a moved config dir); --profile or
// $TREBUCKET_PROFILE overrides it for one process and its children. One
// profile is used without asking; with more, nothing launches until one is
// picked.
//
// profiles.json:
//   {"schema": 1, "profiles": [{"id": "ada", "name": "Ada",
//     "password": "pbkdf2-sha256$<iterations>$<salt b64>$<key b64>" | null,
//     "admin": true, "avatar": null, "local": true, "pads": ["…"]}, …]}
// The id names folders and files and never changes; the name is shown.
// Passwords are not used locally: they are for the remote client.
// `avatar` is reserved.
//
// A local profile is for someone at this screen (a friend visiting): it
// plays and keeps saves like any other, but has no password, is never an
// admin and can do nothing remote, over HTTP, MCP or `trebucket remote`.
//
// `pads` are the gamepads that are this person's (PadDevice::key()), each on
// one profile at most. Only split games (core/players.h) care: everywhere
// else any pad plays as the profile in use.
struct Profile {
    QString id;
    QString name;
    QString password;      // the stored hash; empty = none
    bool admin = false;
    QJsonValue avatar;     // reserved, kept as written
    bool local = false;    // see above
    QStringList pads;      // see above
    QJsonObject extra;     // unknown keys, kept as written

    QString displayName() const { return name.isEmpty() ? id : name; }
    QJsonObject toJson() const;
    static Profile fromJson(const QJsonObject &o);
};

class Profiles {
public:
    static QString path();   // configDir()/profiles.json

    QList<Profile> list;

    // A missing file is no profiles (true).
    bool load(QString *err = nullptr);
    static Profiles loadOrEmpty();
    // Read-modify-write under the file's lock; `fn` returns false to abort.
    static bool modify(const std::function<bool(Profiles &, QString *)> &fn, QString *err = nullptr);
    bool write(const QString &file, QString *err = nullptr) const;

    bool isEmpty() const { return list.isEmpty(); }
    // By id, else by name (case-insensitive).
    const Profile *find(const QString &ref) const;
    Profile *find(const QString &ref);
};

// An id made from a name: lowercase ASCII letters, digits and '-'.
QString profileIdFrom(const QString &name);
// Ids are 1-32 of [a-z0-9_-], starting with a letter or digit, and not one
// of the names a data dir uses (files, wine, deleted.txt…).
bool validProfileId(const QString &id, QString *why = nullptr);

// Salted PBKDF2-HMAC-SHA256.
QString hashPassword(const QString &password);
bool checkPassword(const QString &stored, const QString &password);

// ---- the profile in use ---------------------------------------------------

constexpr const char *kProfileKey = "config/profile";

struct ProfileState {
    bool enabled = false;     // profiles.json lists at least one
    QString id;               // the one in use; empty if none picked
    QString source;           // pinned, env, setting, only (the one profile)
    QString error;            // e.g. the override names no profile
    bool needsPick() const { return enabled && id.isEmpty(); }
};
ProfileState profileState();
// The id in use, or empty (no profiles, or none picked yet).
QString currentProfile();
// For one process (the supervisor): currentProfile() returns `id` from now
// on, whatever profiles.json or the settings say later.
void pinProfile(const QString &id);
// Stores the local choice (empty clears it).
void setLocalProfile(const QString &id);

// Empty when a profile is in use or none is needed; else why not (for
// commands that touch a profile's data or launch).
QString profileProblem();

// A path as written, for profile `id`: "{profile}" in it is replaced by the
// id; without one, "/<id>" is appended. Empty id: the path as it was before
// profiles ({profile} and the slash before it dropped).
QString withProfile(const QString &asWritten, const QString &id);

// The play-time stats file of a game for a profile (stats.json without one).
QString statsFile(const QString &gameFolder, const QString &profile);

// ---- moving data between the layouts --------------------------------------

struct ProfileMove {
    QStringList moved;      // "from -> to"
    QStringList warnings;
    QStringList errors;
};
// Moves a game's unprofiled data (archive-mode data dirs, stats.json,
// screenshots) to profile `id` (toProfile), or the profile's back to the
// unprofiled layout (!toProfile). Missing games are skipped with a warning;
// a running game is an error. With dryRun only lists what would move.
ProfileMove moveProfileData(const Game &g, const QString &id, bool toProfile, bool dryRun = false);

// ---- changing profiles.json (CLI, MCP, window and kiosk share these) ------

struct ProfileOp {
    bool ok = false;
    QString code;       // on failure: invalid, exists, not_found, running, last_admin, local, write_failed
    QString error;
    Profile profile;    // as added/changed/removed
    ProfileMove moved;  // data moved between the layouts (first added, last removed)
    QStringList notes;  // e.g. where a removed profile's data stays
};

// The first profile is an admin and gets the library's unprofiled data
// (moved; refused while any game runs). `id` empty: made from the name.
// `local`: see Profile; refused for the first one, an admin or a password.
ProfileOp addProfile(const QString &name, const QString &id = QString(), bool admin = false,
                     const QString &password = QString(), bool dryRun = false, bool local = false);
// The last one's data moves back to the unprofiled layout; any other's
// stays on disk (listed in notes). Refused while the profile plays, or for
// the last admin while others remain.
ProfileOp removeProfile(const QString &ref, bool dryRun = false);
ProfileOp renameProfile(const QString &ref, const QString &newName, bool dryRun = false);
// Empty password: none.
ProfileOp setProfilePassword(const QString &ref, const QString &password, bool dryRun = false);
ProfileOp setProfileAdmin(const QString &ref, bool admin, bool dryRun = false);
// Makes pad `key` this profile's, taking it from any other. Empty `ref`:
// nobody's.
QString localProfileRefusal(const QString &ref);
ProfileOp assignPad(const QString &key, const QString &ref, bool dryRun = false);
// Whose pad it is, or null.
const Profile *padOwner(const Profiles &ps, const QString &key);
// A local profile, by id or name. Works on the file as it is now.
bool isLocalProfile(const QString &ref);

} // namespace tb
