// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/remote.h"
#include "remote/client.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>
#include <optional>

namespace tb::remote {

// The remote client's operations (core/remote.h has the layout): blocking,
// for the CLI, the `__remote` helper the supervisor runs and background
// jobs. Each uses the sign-in of a local profile ("" without profiles).

struct Error {
    QString message;
    int code = 1;               // a CLI exit code
    bool unreachable = false;   // no answer from the server
};

using Progress = std::function<void(qint64 done, qint64 total)>;

// A client signed in as `localProfile`, for the configured server.
std::unique_ptr<RemoteClient> clientFor(const RemoteConfig &cfg, const QString &localProfile, Error *err);

// Signs `localProfile` in: with a server profile and its password, or with
// the server's key (`key`, the key in `password`). `url` replaces the
// server (empty: the one set). Stores the token in remote.json.
bool login(const QString &url, const QString &localProfile, const QString &name, const QString &password, bool key,
           RemoteSignIn *out, Error *err);
bool logout(const QString &localProfile, Error *err);

// The server's library as `list --json` gives it, each with "added": the
// mirror folder here, if added.
std::optional<QJsonArray> library(const QString &localProfile, Error *err);

// Adds a server game: the mirror folder with its trebucket.json and cover
// (sources come with the first launch, or update()). Returns the folder.
std::optional<QString> add(const QString &localProfile, const QString &id, Error *err);
// Forgets a remote game; `deleteFiles` also deletes its mirror folder.
bool remove(const QString &ref, bool deleteFiles, QString *folder, Error *err);

// How a version here compares with the server's.
struct Check {
    bool downloaded = false;    // its files are here
    bool docChanged = false;
    int files = 0;              // to download (new or changed)
    qint64 bytes = 0;
    int removed = 0;            // files the server dropped
    QString serverError;        // sources missing on the server
    bool available() const { return downloaded && (files > 0 || removed > 0); }
    QJsonObject toJson() const;
};
enum class Fetch {
    Check,       // compare only
    DocIfSame,   // also take the server's trebucket.json and cover when no file changed
    Full,        // download what changed, apply the doc
};
bool update(const QString &folder, const QString &version, const QString &localProfile, Fetch mode, Check *out,
            const Progress &progress, Error *err);

// Two-way sync of an archive-mode version's data dirs with the profile's
// on the server, per file against the state of the last sync: a change
// on one side goes to the other; a file changed on both takes the
// server's copy, this machine's goes to .trebucket-remote/conflicts/.
struct SaveSync {
    int pulled = 0, pushed = 0, deleted = 0;
    QStringList conflicts;      // this machine's copies kept
    bool deferred = false;      // some changes could not be sent yet (the game runs on the server)
    QString summary() const;
    QJsonObject toJson() const;
};
bool syncSaves(const QString &folder, const QString &version, const QString &localProfile, SaveSync *out, Error *err);

// Play time to the server's stats of the profile; queued when it cannot be sent.
bool pushPlayed(const QString &folder, const QString &version, const QString &localProfile, qint64 seconds,
                const QString &lastPlayed, Error *err);
// What was queued for the game and profile (saves to sync, play time).
bool flushPending(const QString &folder, const QString &localProfile, Error *err);
void queueSaves(const QString &folder, const QString &version, const QString &localProfile);
bool hasPending();
// Every remote game, every profile with something queued; the messages of
// what failed.
QStringList syncPending();

// Deletes a version's downloaded sources (keepSources off; the build is kept).
bool dropSources(const QString &folder, const QString &version, Error *err);

// `trebucket __remote prepare|finish FOLDER VERSION --local-profile=P
// [--update] [--played=SECONDS] [--error-file=F]`: run by the supervisor
// around a session of a remote game. Events (JSON lines) on stdout, a log on
// stderr. (Not --profile: main() takes that one.)
int runHelper(const QStringList &args);

} // namespace tb::remote
