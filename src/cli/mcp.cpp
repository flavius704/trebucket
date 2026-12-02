// SPDX-License-Identifier: EUPL-1.2
#include "mcp.h"

#include "core/profiles.h"
#include "core/settings.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSocketNotifier>
#include <QTimer>

#include <cerrno>
#include <cstdio>
#include <memory>
#include <unistd.h>

namespace tb {

namespace {

const QStringList kProtocolVersions{QStringLiteral("2025-06-18"), QStringLiteral("2025-03-26"),
                                    QStringLiteral("2024-11-05")};
constexpr qint64 kMaxBody = 1 << 20;
constexpr int kShortTimeout = 2 * 60 * 1000;
constexpr int kLongTimeout = 60 * 60 * 1000;   // verify/validate --all hash whole archives

const char *kInstructions =
    "trebucket is a game launcher. Each game is a folder with a trebucket.json; the library is a list of "
    "such folders. Refer to a game by its id (from `list`) or its folder path, and to a version as "
    "<game>:<version> (without it the default version is used). Tools return the trebucket CLI's --json "
    "output. `launch` returns as soon as the game is started; use `running`, `stop` and `logs` after it. "
    "Changes to trebucket.json (`set`, `edit`, `version`, `new`) are validated before they are written and "
    "return a diff; dryRun: true previews any write. `remove`, `data_reset`, `prefix_reset` and `build_remove` "
    "(and `remote_remove` with delete) need yes: true: ask the user before passing it. "
    "Archive-mode versions run in a work dir built from archives and folders (layers); what the game "
    "changes is kept in data dirs (see `data`). With keepBuild the work dir is kept between launches and "
    "rebuilt only when a source changes (see `build_list`). `schema` describes trebucket.json. "
    "With profiles (profile_list) each person has their own saved data, play time and screenshots; tools "
    "that act for someone take an optional profile. "
    "Remote games come from another machine's trebucket server (remote_status, remote_list, remote_add); "
    "they launch like any game, `launch` with update: true fetches the server's changes first. "
    "A projectile is a package that builds a game folder: `projectile_inspect` reads one, `projectile_apply` runs "
    "it and stops with outcome needs_answer at any question it needs a person for; shared libraries it "
    "installs are listed by `lib_list`. "
    "When the server forbids code execution, only the tools that read are offered, and only by a game's id; "
    "`forbid_code_execution` turns that on, and nothing here can turn it off.";

struct ToolDef {
    const char *name;
    const char *title;
    const char *description;
    const char *schema;       // JSON Schema of the arguments
    bool readOnly;
    bool destructive;
    int timeoutMs;
    // CLI arguments (without --json) from the tool arguments; empty + err on bad input.
    std::function<QStringList(const QJsonObject &, QString *)> argv;
    bool json = true;
    const char *stdinArg = nullptr;   // this argument's JSON goes to the CLI's stdin
};

QString str(const QJsonObject &o, const char *k) { return o.value(QLatin1String(k)).toString(); }

// A JSON value as one CLI argument that parseCliValue() reads back exactly.
QString jsonArg(const QJsonValue &v)
{
    const QByteArray a = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
    return QString::fromUtf8(a.mid(1, a.size() - 2));
}

bool flag(const QJsonObject &o, const char *k) { return o.value(QLatin1String(k)).toBool(); }

// Tools that act as a profile take an optional `profile` (else the one in
// use where the server runs).
bool takesProfile(const char *tool)
{
    static const QSet<QString> s{QStringLiteral("list"), QStringLiteral("show"), QStringLiteral("cmdline"),
                                 QStringLiteral("launch"), QStringLiteral("data"), QStringLiteral("data_reset"),
                                 QStringLiteral("build_rebuild"), QStringLiteral("remote_status"),
                                 QStringLiteral("remote_list"), QStringLiteral("remote_add"),
                                 QStringLiteral("remote_update")};
    return s.contains(QLatin1String(tool));
}

// What is left while code execution is forbidden: tools that change nothing.
// Not `cmdline`, which reads but prints the server's environment. Listed by
// name, so that a tool added later stays out until someone looks at it.
bool offeredWhenForbidden(const QString &tool)
{
    static const QSet<QString> s{QStringLiteral("list"), QStringLiteral("show"), QStringLiteral("get"),
                                 QStringLiteral("schema"), QStringLiteral("validate"), QStringLiteral("verify"),
                                 QStringLiteral("running"), QStringLiteral("logs"), QStringLiteral("data"),
                                 QStringLiteral("build_list"), QStringLiteral("prefix"), QStringLiteral("remote_status"),
                                 QStringLiteral("remote_list"), QStringLiteral("profile_list"),
                                 QStringLiteral("lib_list"), QStringLiteral("sync_status"), QStringLiteral("config"), QStringLiteral("help"),
                                 QStringLiteral("forbid_code_execution"), QStringLiteral("projectile_inspect")};
    return s.contains(tool);
}

// Why a call cannot go ahead while code execution is forbidden; empty if it
// can. A game named by its folder need not be in the library at all, which
// would reach any trebucket.json on the disk.
QString forbiddenCall(const QString &tool, const QJsonObject &args)
{
    if (!offeredWhenForbidden(tool))
        return codeExecutionRefusal();
    if (tool == QLatin1String("verify") && (flag(args, "store") || flag(args, "force")))
        return codeExecutionRefusal();
    for (const char *k : {"game", "target"}) {
        const QString v = str(args, k);
        if (v.contains(QLatin1Char('/')) || v.contains(QLatin1Char('\\')) || v.startsWith(QLatin1Char('.'))
            || v.startsWith(QLatin1Char('~')) || v.startsWith(QLatin1Char('-')))
            return QStringLiteral("name the game by its id: %1").arg(codeExecutionRefusal());
    }
    return QString();
}

QJsonObject toolSchema(const char *tool, const char *schema)
{
    QJsonObject o = QJsonDocument::fromJson(schema).object();
    if (takesProfile(tool)) {
        QJsonObject props = o.value(QLatin1String("properties")).toObject();
        props.insert(QStringLiteral("profile"),
                     QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                 {QStringLiteral("description"),
                                  QStringLiteral("Profile id or name to act as (see profile_list); default: the one in use "
                                                 "where trebucket runs.")}});
        o.insert(QStringLiteral("properties"), props);
    }
    return o;
}

// Write tools take dryRun; destructive ones need yes: true.
QStringList finish(QStringList v, const QJsonObject &a)
{
    if (flag(a, "dryRun"))
        v << QStringLiteral("--dry-run");
    return v;
}

bool confirmed(const QJsonObject &a, const char *what, QString *err)
{
    if (a.value(QLatin1String("yes")) == QJsonValue(true) || flag(a, "dryRun"))
        return true;
    *err = QStringLiteral("%1. Ask the user first; then call again with yes: true (or dryRun: true to see what "
                          "would happen).").arg(QLatin1String(what));
    return false;
}

bool need(const QJsonObject &o, const char *k, QString *err)
{
    if (!str(o, k).isEmpty())
        return true;
    *err = QStringLiteral("missing argument '%1'").arg(QLatin1String(k));
    return false;
}

// What goes on the command line by itself must not read as an option there: a
// client's `game: "--all"` is not a game, nor is `target: "--yes"` a consent.
bool plainArguments(const QJsonObject &a, QString *err)
{
    for (const char *k : {"game", "target", "folder", "path", "profile", "name", "conflict", "command", "id", "file"}) {
        if (str(a, k).startsWith(QLatin1Char('-'))) {
            *err = QStringLiteral("argument '%1' cannot start with '-'").arg(QLatin1String(k));
            return false;
        }
    }
    return true;
}

const QList<ToolDef> &tools()
{
    static const QList<ToolDef> t{
        {"list", "List games",
         "Lists the library: one row per game with id, title, folder, versions, default version, runner, source "
         "mode, play time, last played and whether it is running.",
         R"({"type":"object","properties":{"filter":{"type":"string","description":"Case-insensitive substring of id, title, developer, publisher, genre, platform, status, year, folder or a custom field; or FIELD=TEXT for one field (status=playing)."}},"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *) {
             QStringList v{QStringLiteral("list")};
             if (!str(a, "filter").isEmpty())
                 v << QStringLiteral("--filter") << str(a, "filter");
             return v;
         }},
        {"show", "Show a game",
         "All details of one game: metadata, versions (runner, mode, layers, patches, data dirs, Wine prefix), "
         "stats, paths and whether it is running.",
         R"({"type":"object","properties":{"game":{"type":"string","description":"Game id or folder."}},"required":["game"],"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             return need(a, "game", err) ? QStringList{QStringLiteral("show"), str(a, "game")} : QStringList();
         }},
        {"get", "Read trebucket.json",
         "Prints one field of a game's trebucket.json, or the whole file without a path. The path is "
         "dot-separated; in arrays of objects a segment may be the element's id (versions.en.executable).",
         R"({"type":"object","properties":{"game":{"type":"string"},"path":{"type":"string","description":"JSON path, e.g. versions.en.source.layers.0.path"}},"required":["game"],"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "game", err))
                 return QStringList();
             QStringList v{QStringLiteral("get"), str(a, "game")};
             if (!str(a, "path").isEmpty())
                 v << str(a, "path");
             return v;
         }},
        {"schema", "trebucket.json schema", "The JSON Schema of trebucket.json, with a description of every field.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("schema")}; }},
        {"validate", "Validate games",
         "Checks trebucket.json files against the schema and the disk: ids, sources, archives, layers, "
         "patches, executables, runners, placeholders, globs. Give a game, or all=true for the whole library.",
         R"({"type":"object","properties":{"game":{"type":"string"},"all":{"type":"boolean"}},"additionalProperties":false})",
         true, false, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (a.value(QLatin1String("all")).toBool())
                 return QStringList{QStringLiteral("validate"), QStringLiteral("--all")};
             return need(a, "game", err) ? QStringList{QStringLiteral("validate"), str(a, "game")} : QStringList();
         }},
        {"migrate", "Upgrade trebucket.json files",
         "Rewrites trebucket.json files that use an older schema in the current one. Give a game, or all=true "
         "for the whole library. validate warns about files that need it.",
         R"({"type":"object","properties":{"game":{"type":"string"},"all":{"type":"boolean"},"dryRun":{"type":"boolean"}},"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             QStringList v{QStringLiteral("migrate")};
             if (a.value(QLatin1String("all")).toBool())
                 v << QStringLiteral("--all");
             else if (need(a, "game", err))
                 v << str(a, "game");
             else
                 return QStringList();
             return finish(v, a);
         }},
        {"verify", "Verify archives",
         "Archive mode: hashes every layer (sha256 of archives, content hash of the files of every layer), "
         "compares with trebucket.json and reads every archive entry back. Slow on big archives. store=true "
         "writes missing hashes (and updates the sha256 of a repacked archive whose files did not change); "
         "force=true also overwrites hashes that do not match. all=true (instead of target) checks every "
         "archive-mode version in the library, read-only.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"all":{"type":"boolean"},"store":{"type":"boolean"},"force":{"type":"boolean"}},"additionalProperties":false})",
         false, false, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (a.value(QLatin1String("all")).toBool())
                 return QStringList{QStringLiteral("verify"), QStringLiteral("--all")};
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("verify"), str(a, "target")};
             if (a.value(QLatin1String("store")).toBool())
                 v << QStringLiteral("--store");
             if (a.value(QLatin1String("force")).toBool())
                 v << QStringLiteral("--force");
             return v;
         }},
        {"cmdline", "Command line", "The final command line, working dir and environment of a version.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"}},"required":["target"],"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             return need(a, "target", err) ? QStringList{QStringLiteral("cmdline"), str(a, "target")} : QStringList();
         }},
        {"launch", "Launch a game",
         "Starts a game and returns at once (if the trebucket window is open the game is started by it). "
         "Fails with \"running\" if a version of the game already runs.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"update":{"type":"boolean","description":"A remote game (remote_status) fetches what changed on its server first; without it, the version here is played."}},"required":["target"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("launch"), str(a, "target"), QStringLiteral("--detach")};
             if (flag(a, "update"))
                 v << QStringLiteral("--update");
             return v;
         }},
        {"running", "Running games", "Lists the running sessions: game, version, pid, start time.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("running")}; }},
        {"stop", "Stop a game",
         "Stops a running game like the window's Stop button; archive-mode changes are saved first.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"timeout":{"type":"integer","minimum":1,"description":"Seconds to wait for the session to end."}},"required":["target"],"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("stop"), str(a, "target")};
             if (a.value(QLatin1String("timeout")).toInt() > 0)
                 v << QStringLiteral("--timeout") << QString::number(a.value(QLatin1String("timeout")).toInt());
             return v;
         }},
        {"disc", "Change disc",
         "Lists a running game's drives and discs, or changes the disc: next, previous, eject or a disc number.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"disc":{"type":"string","description":"next, previous, eject or a disc number; leave out to list"},"drive":{"type":"string","description":"Drive letter, when the version has several drives."}},"required":["target"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("disc"), str(a, "target")};
             if (!str(a, "disc").isEmpty())
                 v << str(a, "disc");
             if (!str(a, "drive").isEmpty())
                 v << QStringLiteral("--drive") << str(a, "drive");
             return v;
         }},
        {"logs", "Session logs",
         "Lists a game's session logs, newest first, or with last=true returns the newest log's content.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"last":{"type":"boolean"}},"required":["target"],"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("logs"), str(a, "target")};
             if (a.value(QLatin1String("last")).toBool())
                 v << QStringLiteral("--last");
             return v;
         }},
        {"data", "Saved data",
         "Archive mode: what a version's data dirs hold over its layers (saves, config, deleted paths).",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"diff":{"type":"boolean","description":"Compare with the layers: new, changed, deleted."}},"required":["target"],"additionalProperties":false})",
         true, false, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("data"), str(a, "target")};
             if (a.value(QLatin1String("diff")).toBool())
                 v << QStringLiteral("--diff");
             return v;
         }},
        // ---- writes ----
        {"new", "Create a game entry",
         "Creates trebucket.json in an existing folder from a template and adds the folder to the library. "
         "One version \"main\" is created; check it with cmdline/validate and change it with set/edit.",
         R"({"type":"object","properties":{"folder":{"type":"string","description":"Absolute path of an existing folder without trebucket.json."},"title":{"type":"string"},"template":{"type":"string","enum":["native","wine","dosbox-x","custom"],"description":"Default native."},"id":{"type":"string","description":"Default: a slug of the title."},"source":{"type":"string","description":"A folder (default .) or a .zip/.7z archive (archive mode), relative to the game folder."},"executable":{"type":"string"},"dryRun":{"type":"boolean"}},"required":["folder","title"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "folder", err) || !need(a, "title", err))
                 return QStringList();
             QStringList v{QStringLiteral("new"), str(a, "folder"), QStringLiteral("--title"), str(a, "title")};
             for (const char *k : {"template", "id", "source", "executable"})
                 if (!str(a, k).isEmpty())
                     v << QStringLiteral("--%1").arg(QLatin1String(k)) << str(a, k);
             return finish(v, a);
         }},
        {"add", "Add a game folder",
         "Adds a folder that already has a trebucket.json to the library (never twice).",
         R"({"type":"object","properties":{"folder":{"type":"string","description":"Absolute path of the game folder."},"dryRun":{"type":"boolean"}},"required":["folder"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             return need(a, "folder", err) ? finish({QStringLiteral("add"), str(a, "folder")}, a) : QStringList();
         }},
        {"set", "Change one field",
         "Sets or deletes one field of a game's trebucket.json. The path is dot-separated; in arrays of objects a "
         "segment may be the element's id (versions.en.executable), and a last segment \"+\" appends to an "
         "array. Missing objects on the path are created. The result is validated first and nothing is written "
         "if it would be invalid (unless force). Returns the diff.",
         R"({"type":"object","properties":{"game":{"type":"string"},"path":{"type":"string"},"value":{"description":"Any JSON value."},"delete":{"type":"boolean","description":"Delete the field instead."},"force":{"type":"boolean","description":"Write even if the result is invalid."},"dryRun":{"type":"boolean"}},"required":["game","path"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "game", err) || !need(a, "path", err))
                 return QStringList();
             QStringList v{QStringLiteral("set"), str(a, "game"), str(a, "path")};
             if (flag(a, "delete")) {
                 v << QStringLiteral("--delete");
             } else if (a.contains(QLatin1String("value"))) {
                 v << jsonArg(a.value(QLatin1String("value")));
             } else {
                 *err = QStringLiteral("give a value, or delete: true");
                 return QStringList();
             }
             if (flag(a, "force"))
                 v << QStringLiteral("--force");
             return finish(v, a);
         }},
        {"edit", "Merge into trebucket.json",
         "Applies a JSON merge patch (RFC 7396) to a game's trebucket.json: objects merge, null deletes a key, "
         "arrays are replaced whole. Validated like set. Returns the diff.",
         R"({"type":"object","properties":{"game":{"type":"string"},"patch":{"type":"object","description":"The merge patch."},"force":{"type":"boolean","description":"Write even if the result is invalid."},"dryRun":{"type":"boolean"}},"required":["game","patch"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "game", err))
                 return QStringList();
             if (!a.value(QLatin1String("patch")).isObject()) {
                 *err = QStringLiteral("patch must be an object");
                 return QStringList();
             }
             QStringList v{QStringLiteral("edit"), str(a, "game"), QStringLiteral("--patch"), QStringLiteral("-")};
             if (flag(a, "force"))
                 v << QStringLiteral("--force");
             return finish(v, a);
         },
         true, "patch"},
        {"version", "Add, remove or pick a version",
         "add: copies a version (from, default: the default version) under a new id with its own data dir, and "
         "merges patch (a JSON merge patch) into the copy. remove: removes a version from trebucket.json (not "
         "the last one); its data dir stays on disk. default: makes it the version started by default.",
         R"({"type":"object","properties":{"action":{"type":"string","enum":["add","remove","default"]},"target":{"type":"string","description":"<game>:<version id>; for add the new id."},"from":{"type":"string","description":"add: version to copy."},"label":{"type":"string","description":"add: label of the new version."},"patch":{"type":"object","description":"add: merge patch for the copy."},"dryRun":{"type":"boolean"}},"required":["action","target"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "action", err) || !need(a, "target", err))
                 return QStringList();
             const QString action = str(a, "action");
             if (action != QLatin1String("add") && action != QLatin1String("remove") && action != QLatin1String("default")) {
                 *err = QStringLiteral("action must be add, remove or default");
                 return QStringList();
             }
             QStringList v{QStringLiteral("version"), action, str(a, "target")};
             if (action == QLatin1String("add")) {
                 if (!str(a, "from").isEmpty())
                     v << QStringLiteral("--from") << str(a, "from");
                 if (!str(a, "label").isEmpty())
                     v << QStringLiteral("--label") << str(a, "label");
                 if (a.contains(QLatin1String("patch"))) {
                     if (!a.value(QLatin1String("patch")).isObject()) {
                         *err = QStringLiteral("patch must be an object");
                         return QStringList();
                     }
                     v << QStringLiteral("--patch") << QStringLiteral("-");
                 }
             } else if (a.contains(QLatin1String("from")) || a.contains(QLatin1String("label")) || a.contains(QLatin1String("patch"))) {
                 *err = QStringLiteral("from, label and patch are for action add");
                 return QStringList();
             }
             return finish(v, a);
         },
         true, "patch"},
        {"remove", "Remove a game from the library",
         "Forgets a game: its folder is removed from the library list. No file is deleted, and `add` brings it "
         "back. Needs yes: true.",
         R"({"type":"object","properties":{"game":{"type":"string"},"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"required":["game"],"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "game", err) || !confirmed(a, "remove takes the game out of the library", err))
                 return QStringList();
             return finish({QStringLiteral("remove"), str(a, "game")}, a);
         }},
        {"data_reset", "Reset saved data",
         "Archive mode: moves a version's data dirs (saves, settings: everything the game wrote) aside to "
         "<dir>.bak-<date>, so the next launch starts from the plain layers. Data dirs shared with other "
         "versions are reset for them too. Needs yes: true; dryRun shows what would move.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"required":["target"],"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err) || !confirmed(a, "data_reset moves the saves and settings aside", err))
                 return QStringList();
             return finish({QStringLiteral("data"), str(a, "target"), QStringLiteral("--reset"), QStringLiteral("--yes")}, a);
         }},
        {"build_list", "Kept builds",
         "Archive-mode versions with keepBuild keep their work dir (<workRoot>/<game>@<version>) between "
         "launches. Lists them: game, version, status (current, changed, outdated, sources-missing, incomplete, "
         "running, unsaved, not-kept, moved, orphan), size, built and last launch, the work roots and the "
         "automatic removal setting (expiryDays, 0 = never).",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("build"), QStringLiteral("list")}; }},
        {"build_remove", "Remove kept builds",
         "Deletes a kept build from its work root (the next launch builds it again); the saves in the data dirs "
         "stay. Give a target (all versions of a game without :version), or all=true for every kept build. "
         "Never one in use; one with unsaved changes (a session that ended badly) only with force. Needs yes: true.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"all":{"type":"boolean"},"force":{"type":"boolean","description":"Also remove builds whose changes were not saved."},"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             QStringList v{QStringLiteral("build"), QStringLiteral("remove")};
             if (flag(a, "all")) {
                 if (a.contains(QLatin1String("target"))) {
                     *err = QStringLiteral("give target or all, not both");
                     return QStringList();
                 }
                 v << QStringLiteral("--all");
             } else if (need(a, "target", err)) {
                 v << str(a, "target");
             } else {
                 return QStringList();
             }
             if (!confirmed(a, "build_remove deletes kept builds", err))
                 return QStringList();
             v << QStringLiteral("--yes");
             if (flag(a, "force"))
                 v << QStringLiteral("--force");
             return finish(v, a);
         }},
        {"build_prune", "Prune old kept builds",
         "Removes the kept builds not launched on this machine for the configured number of days "
         "(archive/buildExpiryDays; 0 = never, then nothing is removed). Never one in use or with unsaved "
         "changes.",
         R"({"type":"object","properties":{"dryRun":{"type":"boolean"}},"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *) { return finish({QStringLiteral("build"), QStringLiteral("prune")}, a); }},
        {"build_rebuild", "Rebuild a kept build",
         "Builds a version's kept build again from its sources now, without starting the game, and returns at "
         "once (a big build takes a while: watch build_list, status incomplete until it is done). Only for "
         "archive-mode versions with keepBuild; fails with \"running\" while the game runs.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"dryRun":{"type":"boolean"}},"required":["target"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             return finish({QStringLiteral("build"), QStringLiteral("rebuild"), str(a, "target"), QStringLiteral("--detach")}, a);
         }},
        {"prefix", "Wine prefix",
         "Wine versions: the prefix path, whether it exists, whether trebucket created it, which versions use it.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"}},"required":["target"],"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             return need(a, "target", err) ? QStringList{QStringLiteral("prefix"), str(a, "target")} : QStringList();
         }},
        {"prefix_reset", "Delete a Wine prefix",
         "Deletes a version's Wine prefix; it is created again on the next launch (registry files are imported "
         "again). Save dirs linked out of the prefix (wine.saveDirs) are kept; anything else in it, such as "
         "settings or saves the game keeps inside the prefix, is lost. Prefixes trebucket did not create also "
         "need force. Needs yes: true.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"force":{"type":"boolean"},"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"required":["target"],"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err) || !confirmed(a, "prefix_reset deletes the Wine prefix", err))
                 return QStringList();
             QStringList v{QStringLiteral("prefix"), str(a, "target"), QStringLiteral("--reset"), QStringLiteral("--yes")};
             if (flag(a, "force"))
                 v << QStringLiteral("--force");
             return finish(v, a);
         }},
        {"remote_status", "Remote server",
         "This machine as a client of another trebucket's server (serve): the server URL, the sign-ins (by local "
         "profile), where remote games are kept, keepSources and syncSaves, the remote games added here, and "
         "whether anything waits to be sent. The user signs in and sets the URL (CLI `remote login`/`remote url` "
         "or the window); this server does not.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("remote"), QStringLiteral("status")}; }},
        {"remote_list", "Games on the remote server",
         "The remote server's library, each with \"added\": its folder here if added. Uses the profile's sign-in.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("remote"), QStringLiteral("list")}; }},
        {"remote_add", "Add a remote game",
         "Adds a game of the remote server to this machine's library (its trebucket.json and cover; the files "
         "come with the first launch or remote_update).",
         R"({"type":"object","properties":{"id":{"type":"string","description":"The game's id on the server (remote_list)."},"dryRun":{"type":"boolean"}},"required":["id"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             return need(a, "id", err) ? finish({QStringLiteral("remote"), QStringLiteral("add"), str(a, "id")}, a)
                                       : QStringList();
         }},
        {"remote_remove", "Remove a remote game",
         "Forgets a remote game here; the server keeps it. delete: true also deletes its folder here (downloads, "
         "saves kept here, anything not yet sent) and its kept builds, and needs yes: true.",
         R"({"type":"object","properties":{"game":{"type":"string","description":"Id or folder."},"delete":{"type":"boolean"},"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"required":["game"],"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "game", err))
                 return QStringList();
             QStringList v{QStringLiteral("remote"), QStringLiteral("remove"), str(a, "game")};
             if (flag(a, "delete")) {
                 if (!confirmed(a, "remote_remove with delete deletes the game's files here", err))
                     return QStringList();
                 v << QStringLiteral("--delete") << QStringLiteral("--yes");
             }
             return finish(v, a);
         }},
        {"remote_update", "Update a remote game",
         "Downloads what changed on the server for a remote game's version (the build is remade at the next "
         "launch); check: true (or dryRun) only compares and says whether an update is available.",
         R"({"type":"object","properties":{"target":{"type":"string","description":"<game>[:<version>]"},"check":{"type":"boolean"},"dryRun":{"type":"boolean"}},"required":["target"],"additionalProperties":false})",
         false, false, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "target", err))
                 return QStringList();
             QStringList v{QStringLiteral("remote"), QStringLiteral("update"), str(a, "target")};
             if (flag(a, "check"))
                 v << QStringLiteral("--check");
             return finish(v, a);
         }},
        {"remote_sync", "Send what waits for the server",
         "Sends what remote games queued while their server could not be reached (saves, play time), for every "
         "profile. Fails while anything is still queued.",
         R"({"type":"object","properties":{},"additionalProperties":false})", false, false, kLongTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("remote"), QStringLiteral("sync")}; }},
        {"lib_list", "Shared libraries",
         "The shared libraries installed (a DirectDraw wrapper, a runtime: files many games use, taken into a "
         "version as a layer {\"lib\": name, \"version\"?: v}): name, version, description, licence, DLL "
         "overrides, registry files, where each came from and which game versions take it. Projectiles install "
         "them with flib; removing one is left to the person (trebucket lib remove).",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("lib"), QStringLiteral("list")}; }},
        {"profile_list", "Profiles",
         "The people sharing the library (profiles.json): id, name, admin, whether a password is set, and which "
         "one is in use where trebucket runs. Without profiles everyone shares the saves and stats.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("profile"), QStringLiteral("list")}; }},
        {"profile_add", "Add a profile",
         "Adds a profile. The id (folder names) is made from the name unless given and never changes. The first "
         "profile is an admin and gets the saved data everyone used so far (moved into its dirs; refused while "
         "any game runs). With two or more, nothing launches until a profile is picked (profile_use).",
         R"({"type":"object","properties":{"name":{"type":"string"},"id":{"type":"string","description":"1-32 of a-z 0-9 _ -"},"admin":{"type":"boolean"},"password":{"type":"string","description":"Optional; stored as a salted hash, used by remote clients."},"local":{"type":"boolean","description":"A Local profile: for a guest, on this machine only. No password, not admin, no remote access of any kind."},"dryRun":{"type":"boolean"}},"required":["name"],"additionalProperties":false})",
         false, false, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "name", err))
                 return QStringList();
             QStringList v{QStringLiteral("profile"), QStringLiteral("add"), str(a, "name")};
             if (flag(a, "local"))
                 v << QStringLiteral("--local");
             if (!str(a, "id").isEmpty())
                 v << QStringLiteral("--id") << str(a, "id");
             if (flag(a, "admin"))
                 v << QStringLiteral("--admin");
             if (!str(a, "password").isEmpty())
                 v << QStringLiteral("--password-stdin");
             return finish(v, a);
         },
         true, "password"},
        {"profile_remove", "Remove a profile",
         "Removes a profile. Its saved data stays on disk; the last profile's data moves back to the shared "
         "layout. Refused while the profile plays, and for the only admin while others remain. Needs yes: true.",
         R"({"type":"object","properties":{"profile":{"type":"string","description":"Id or name."},"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"required":["profile"],"additionalProperties":false})",
         false, true, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "profile", err) || !confirmed(a, "profile_remove removes a profile", err))
                 return QStringList();
             return finish({QStringLiteral("profile"), QStringLiteral("remove"), str(a, "profile"), QStringLiteral("--yes")}, a);
         }},
        {"profile_rename", "Rename a profile",
         "Changes a profile's shown name; the id (folder names) stays.",
         R"({"type":"object","properties":{"profile":{"type":"string","description":"Id or name."},"name":{"type":"string"},"dryRun":{"type":"boolean"}},"required":["profile","name"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "profile", err) || !need(a, "name", err))
                 return QStringList();
             return finish({QStringLiteral("profile"), QStringLiteral("rename"), str(a, "profile"), str(a, "name")}, a);
         }},
        {"profile_password", "Set a profile's password",
         "Sets a profile's password (stored as a salted hash, used by remote clients), or clears it.",
         R"({"type":"object","properties":{"profile":{"type":"string","description":"Id or name."},"password":{"type":"string"},"clear":{"type":"boolean"},"dryRun":{"type":"boolean"}},"required":["profile"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "profile", err))
                 return QStringList();
             if (flag(a, "clear") == !str(a, "password").isEmpty()) {
                 *err = QStringLiteral("give password or clear: true");
                 return QStringList();
             }
             QStringList v{QStringLiteral("profile"), QStringLiteral("passwd"), str(a, "profile")};
             if (flag(a, "clear"))
                 v << QStringLiteral("--clear");
             return finish(v, a);
         },
         true, "password"},
        {"profile_admin", "Admin flag of a profile",
         "Makes a profile an admin, or (admin: false) no longer one; the only admin stays one.",
         R"({"type":"object","properties":{"profile":{"type":"string","description":"Id or name."},"admin":{"type":"boolean"},"dryRun":{"type":"boolean"}},"required":["profile","admin"],"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "profile", err))
                 return QStringList();
             QStringList v{QStringLiteral("profile"), QStringLiteral("admin"), str(a, "profile")};
             if (!flag(a, "admin"))
                 v << QStringLiteral("--off");
             return finish(v, a);
         }},
        {"profile_use", "Pick the profile",
         "Picks the profile used where trebucket runs (stored locally, not in a shared config dir); clear: true "
         "forgets the choice.",
         R"({"type":"object","properties":{"profile":{"type":"string","description":"Id or name."},"clear":{"type":"boolean"},"dryRun":{"type":"boolean"}},"additionalProperties":false})",
         false, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (flag(a, "clear") == !str(a, "profile").isEmpty()) {
                 *err = QStringLiteral("give profile or clear: true");
                 return QStringList();
             }
             QStringList v{QStringLiteral("profile"), QStringLiteral("use")};
             if (flag(a, "clear"))
                 v << QStringLiteral("--clear");
             else
                 v << str(a, "profile");
             return finish(v, a);
         }},
        {"sync", "Sync the local copy",
         "With the config folder on a share (config dir), trebucket keeps a local copy of the config, each "
         "game's trebucket.json, play time, cover and the saves of builds kept here, used while the share cannot "
         "be reached. This syncs both sides: one-sided changes are copied, play time and the library merge, "
         "and a file changed on both sides keeps the share's version and saves the local one as a conflict copy "
         "(see sync_status). light: only the config, trebucket.json and play time.",
         R"({"type":"object","properties":{"light":{"type":"boolean"}},"additionalProperties":false})",
         false, false, kLongTimeout,
         [](const QJsonObject &a, QString *) {
             QStringList v{QStringLiteral("sync")};
             if (flag(a, "light"))
                 v << QStringLiteral("--light");
             return v;
         }},
        {"sync_status", "Local copy status",
         "Whether the shared config folder and each game folder can be reached, and the numbered conflicts "
         "(a file changed both here and on the share).",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("sync"), QStringLiteral("status")}; }},
        {"sync_resolve", "Resolve a sync conflict",
         "Picks a side of a conflict from sync_status (number, or all): useLocal: true puts the local version in "
         "place of the shared one, false keeps the shared one; either way the other version is deleted. Needs "
         "yes: true.",
         R"({"type":"object","properties":{"conflict":{"type":"string","description":"Number from sync_status, or all."},"useLocal":{"type":"boolean"},"yes":{"type":"boolean","description":"true once the user has confirmed."}},"required":["conflict","useLocal"],"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "conflict", err) || !confirmed(a, "sync_resolve deletes one of the two versions", err))
                 return QStringList();
             if (!a.value(QLatin1String("useLocal")).isBool()) {
                 *err = QStringLiteral("missing argument 'useLocal'");
                 return QStringList();
             }
             return QStringList{QStringLiteral("sync"), QStringLiteral("resolve"), str(a, "conflict"),
                                flag(a, "useLocal") ? QStringLiteral("--use-local") : QStringLiteral("--keep")};
         }},
        {"forbid_code_execution", "Forbid code execution",
         "Stops this machine running anything for good: no game, hook or runner starts, and the server only hands "
         "out files. Nothing in trebucket can undo it, only editing its settings file by hand on this machine. "
         "Needs yes: true; dryRun shows what would happen.",
         R"({"type":"object","properties":{"yes":{"type":"boolean","description":"true once the user has confirmed."},"dryRun":{"type":"boolean"}},"additionalProperties":false})",
         false, true, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!confirmed(a, "forbid_code_execution cannot be undone from here", err))
                 return QStringList();
             return finish({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("forbid"), QStringLiteral("--yes")}, a);
         }},
        {"config", "Launcher config",
         "Where trebucket keeps its library and settings, the runners (name -> binary) and the MCP state.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, kShortTimeout,
         [](const QJsonObject &, QString *) { return QStringList{QStringLiteral("config")}; }},
        {"projectile_inspect", "Inspect a projectile",
         "Checks a projectile (.projectile zip) and returns its script, every URL, hash, question, bundled file and "
         "everything the game it builds could run, and whether each pinned bundle (<name>.bundle or <name>-<bundle name>.bundle beside it) is used. "
         "Reads only; nothing in it runs.",
         R"({"type":"object","properties":{"file":{"type":"string","description":"Path of the .projectile file"}},"required":["file"],"additionalProperties":false})",
         true, false, kShortTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "file", err))
                 return QStringList();
             return QStringList{QStringLiteral("projectile"), QStringLiteral("inspect"), str(a, "file")};
         }},
        {"projectile_apply", "Apply a projectile",
         "Runs a projectile, which builds a new game folder. Inspect it first and tell the user what it fetches. "
         "A script ending in build_config() adds the game to the library and reports it under `game`. A run with "
         "nobody to ask stops with outcome needs_answer and `need` saying what it needs: {kind:\"ask\",text} for a "
         "question, {kind:\"file\",text} for a file, {kind:\"folder\",text} for a folder to copy in (answer with files, text to the folder's absolute path), {kind:\"accept\",file,sha256,known} for a file whose hash does "
         "not match or is unknown, {kind:\"config\",text,sha256} for the game entry and the commands it runs, {kind:\"runner\",text,runner} "
         "when a helper program (innoextract for an installer, cdrdao to rip a disc with audio) is not installed (answer "
         "with files, text to the absolute path; it is saved as that runner), {kind:\"disc\",text,drives} for a CD "
         "(answer with files, text to the path of a .iso/.cue/.mds image, or to a drive's device from drives to rip "
         "the disc in it: ask the user which and to insert the disc), {kind:\"floppy\",text,drives} the same for a "
         "floppy disk (a .ima/.img/.imd image, or a floppy drive's device). Files "
         "already got are kept, so call again with the same arguments plus the answer. Those decisions belong to the "
         "user: put the question to them, and pass accept only after they agree to that file or entry at their own "
         "risk. Never pass accept on your own.",
         R"({"type":"object","properties":{"file":{"type":"string","description":"Path of the .projectile file"},"into":{"type":"string","description":"Folder of games; default: the setting library/gamesDir"},"fetch":{"type":"boolean","description":"Allow downloads"},"from":{"type":"array","items":{"type":"string"},"description":"Folders fget(name, \"local\") looks in"},"accept":{"type":"array","items":{"type":"string"},"description":"sha256:... (or disc-sha256:... for a disc image, floppy-sha256:... for a floppy image) of files and game entries the user accepted at their own risk"},"answers":{"type":"object","additionalProperties":{"type":"boolean"},"description":"Question text to the user's answer"},"files":{"type":"object","additionalProperties":{"type":"string"},"description":"Prompt text (for a folder: the folder name in need.text) to the path the user gave"}},"required":["file"],"additionalProperties":false})",
         false, false, kLongTimeout,
         [](const QJsonObject &a, QString *err) {
             if (!need(a, "file", err))
                 return QStringList();
             QStringList v{QStringLiteral("projectile"), QStringLiteral("apply"), str(a, "file")};
             if (!str(a, "into").isEmpty())
                 v << QStringLiteral("--into") << str(a, "into");
             if (flag(a, "fetch"))
                 v << QStringLiteral("--fetch");
             for (const QJsonValue &x : a.value(QLatin1String("from")).toArray())
                 v << QStringLiteral("--from") << x.toString();
             for (const QJsonValue &x : a.value(QLatin1String("accept")).toArray())
                 v << QStringLiteral("--accept") << x.toString();
             const QJsonObject answers = a.value(QLatin1String("answers")).toObject();
             for (auto it = answers.begin(); it != answers.end(); ++it)
                 v << QStringLiteral("--answer")
                   << it.key() + (it.value().toBool() ? QStringLiteral("=Y") : QStringLiteral("=N"));
             const QJsonObject files = a.value(QLatin1String("files")).toObject();
             for (auto it = files.begin(); it != files.end(); ++it)
                 v << QStringLiteral("--file") << it.key() + QLatin1Char('=') + it.value().toString();
             return v;
         }},
        {"help", "CLI help", "The trebucket CLI help: the overview, or one command's help with every --json shape.",
         R"({"type":"object","properties":{"command":{"type":"string"}},"additionalProperties":false})", true, false,
         kShortTimeout,
         [](const QJsonObject &a, QString *) {
             QStringList v{QStringLiteral("help")};
             if (!str(a, "command").isEmpty())
                 v << str(a, "command");
             return v;
         },
         false},
    };
    return t;
}

QJsonObject rpcResult(const QJsonValue &id, const QJsonObject &result)
{
    return QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), id},
                       {QStringLiteral("result"), result}};
}

QJsonObject rpcError(const QJsonValue &id, int code, const QString &message)
{
    return QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code},
                                                             {QStringLiteral("message"), message}}}};
}

QJsonObject toolResult(const QString &text, bool isError)
{
    return QJsonObject{{QStringLiteral("content"),
                        QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                               {QStringLiteral("text"), text}}}},
                       {QStringLiteral("isError"), isError}};
}

QByteArray compact(const QJsonObject &o) { return QJsonDocument(o).toJson(QJsonDocument::Compact); }

void writeAll(int fd, const QByteArray &data)
{
    qint64 off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.constData() + off, size_t(data.size() - off));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        off += n;
    }
}

} // namespace

McpServer::McpServer(QObject *parent) : QObject(parent) {}
McpServer::~McpServer() = default;

void McpServer::callTool(const QString &name, QJsonObject args, const QString &profile,
                         const std::function<void(const QJsonObject &)> &result)
{
    const ToolDef *def = nullptr;
    for (const ToolDef &t : tools())
        if (name == QLatin1String(t.name))
            def = &t;
    if (!def) {
        result(toolResult(QStringLiteral("unknown tool '%1'").arg(name), true));
        return;
    }
    if (!codeExecutionAllowed()) {
        if (const QString why = forbiddenCall(name, args); !why.isEmpty()) {
            result(toolResult(why, true));
            return;
        }
    }
    // A Local profile has no remote access: not to act as one, and not to
    // make one the profile in use from here.
    {
        QString acting = takesProfile(def->name) || name == QLatin1String("profile_use") ? str(args, "profile") : QString();
        if (acting.isEmpty())
            acting = profile.isEmpty() ? currentProfile() : profile;
        if (isLocalProfile(acting)) {
            result(toolResult(localProfileRefusal(acting), true));
            return;
        }
    }
    // Only for the tools whose `profile` is the one they act as (for
    // profile_remove it names the profile to remove).
    if (takesProfile(def->name) && str(args, "profile").isEmpty() && !profile.isEmpty())
        args.insert(QStringLiteral("profile"), profile);
    QString err;
    QStringList argv = plainArguments(args, &err) ? def->argv(args, &err) : QStringList();
    if (argv.isEmpty()) {
        result(toolResult(err, true));
        return;
    }
    if (def->json)
        argv << QStringLiteral("--json");
    if (takesProfile(def->name) && !str(args, "profile").isEmpty())
        argv.prepend(QStringLiteral("--profile=") + str(args, "profile"));
    QByteArray input;
    if (def->stdinArg && args.contains(QLatin1String(def->stdinArg))) {
        const QJsonValue v = args.value(QLatin1String(def->stdinArg));
        input = v.isString() ? v.toString().toUtf8() + '\n'
                : v.isObject() ? QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact)
                               : QJsonDocument(v.toArray()).toJson(QJsonDocument::Compact);
    }
    auto *p = new QProcess(this);
    p->setProgram(QCoreApplication::applicationFilePath());
    p->setArguments(argv);
    p->setProcessChannelMode(QProcess::SeparateChannels);
    auto *timer = new QTimer(p);
    timer->setSingleShot(true);
    auto finished = std::make_shared<bool>(false);
    const auto finish = [p, result, finished](const QJsonObject &r) {
        if (*finished)
            return;
        *finished = true;
        result(r);
        p->deleteLater();
    };
    QObject::connect(timer, &QTimer::timeout, p, [p, finish, def] {
        p->kill();
        finish(toolResult(QStringLiteral("%1 timed out after %2 s").arg(QLatin1String(def->name)).arg(def->timeoutMs / 1000),
                          true));
    });
    QObject::connect(p, &QProcess::errorOccurred, p, [p, finish](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            finish(toolResult(QStringLiteral("cannot run trebucket: %1").arg(p->errorString()), true));
    });
    const bool waitsForAnswer = def->name == QLatin1String("projectile_apply");
    QObject::connect(p, &QProcess::finished, p, [p, finish, waitsForAnswer](int code, QProcess::ExitStatus st) {
        const QByteArray raw = p->readAllStandardOutput();
        // The CLI indents its JSON; clients pay for every byte of it.
        const QJsonDocument d = QJsonDocument::fromJson(raw);
        const QString out = d.isNull() ? QString::fromUtf8(raw).trimmed()
                                       : QString::fromUtf8(d.toJson(QJsonDocument::Compact));
        const QString errText = QString::fromUtf8(p->readAllStandardError()).trimmed();
        // A projectile waiting for an answer (exit 6) has not failed: its
        // report says what to ask.
        const bool failed = st != QProcess::NormalExit || (code != 0 && !(waitsForAnswer && code == 6));
        QString text = out;
        if (failed) {
            text = errText.isEmpty() ? out : out.isEmpty() ? errText : out + QLatin1Char('\n') + errText;
            if (text.isEmpty())
                text = QStringLiteral("trebucket exited with %1").arg(code);
        } else if (text.isEmpty()) {
            text = QStringLiteral("(no output)");
        }
        finish(toolResult(text, failed));
    });
    timer->start(def->timeoutMs);
    if (input.isNull()) {
        p->setStandardInputFile(QProcess::nullDevice());
        p->start(QIODevice::ReadOnly);
    } else {
        p->start(QIODevice::ReadWrite);
        p->write(input);
        p->closeWriteChannel();
    }
}

bool McpServer::handle(const QJsonValue &msgValue, const std::function<void(const QJsonObject &)> &reply,
                       const QString &profile)
{
    if (!msgValue.isObject()) {
        reply(rpcError(QJsonValue::Null, -32600, msgValue.isArray() ? QStringLiteral("batches are not supported")
                                                                     : QStringLiteral("invalid request")));
        return true;
    }
    const QJsonObject msg = msgValue.toObject();
    const QString method = msg.value(QLatin1String("method")).toString();
    const bool isRequest = msg.contains(QLatin1String("id")) && !method.isEmpty();
    if (!isRequest)
        return false;   // notifications (initialized, cancelled) and responses need no answer
    const QJsonValue id = msg.value(QLatin1String("id"));
    const QJsonObject params = msg.value(QLatin1String("params")).toObject();

    if (method == QLatin1String("initialize")) {
        const QString asked = params.value(QLatin1String("protocolVersion")).toString();
        reply(rpcResult(id, QJsonObject{
            {QStringLiteral("protocolVersion"), kProtocolVersions.contains(asked) ? asked : kProtocolVersions.first()},
            {QStringLiteral("capabilities"),
             QJsonObject{{QStringLiteral("tools"), QJsonObject{{QStringLiteral("listChanged"), false}}}}},
            {QStringLiteral("serverInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("trebucket")},
                                                      {QStringLiteral("title"), QStringLiteral("trebucket game launcher")},
                                                      {QStringLiteral("version"), QStringLiteral(TREBUCKET_VERSION)}}},
            {QStringLiteral("instructions"), QString::fromUtf8(kInstructions)}}));
        return true;
    }
    if (method == QLatin1String("ping")) {
        reply(rpcResult(id, QJsonObject()));
        return true;
    }
    if (method == QLatin1String("tools/list")) {
        QJsonArray arr;
        const bool allowed = codeExecutionAllowed();
        for (const ToolDef &t : tools()) {
            if (!allowed && !offeredWhenForbidden(QLatin1String(t.name)))
                continue;
            arr.append(QJsonObject{
                {QStringLiteral("name"), QLatin1String(t.name)},
                {QStringLiteral("title"), QLatin1String(t.title)},
                {QStringLiteral("description"), QString::fromUtf8(t.description)},
                {QStringLiteral("inputSchema"), toolSchema(t.name, t.schema)},
                {QStringLiteral("annotations"), QJsonObject{{QStringLiteral("readOnlyHint"), t.readOnly},
                                                            {QStringLiteral("destructiveHint"), t.destructive},
                                                            {QStringLiteral("openWorldHint"), false}}}});
        }
        reply(rpcResult(id, QJsonObject{{QStringLiteral("tools"), arr}}));
        return true;
    }
    if (method == QLatin1String("tools/call")) {
        const QString name = params.value(QLatin1String("name")).toString();
        bool known = false;
        for (const ToolDef &t : tools())
            known = known || name == QLatin1String(t.name);
        if (!known) {
            reply(rpcError(id, -32602, QStringLiteral("unknown tool '%1'").arg(name)));
            return true;
        }
        callTool(name, params.value(QLatin1String("arguments")).toObject(), profile,
                 [reply, id](const QJsonObject &r) { reply(rpcResult(id, r)); });
        return true;
    }
    reply(rpcError(id, -32601, QStringLiteral("method not found: %1").arg(method)));
    return true;
}

// ---- stdio ------------------------------------------------------------------

void McpServer::serveStdio(const std::function<void()> &done)
{
    m_stdioDone = done;
    auto *n = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    const auto maybeDone = [this] {
        if (m_stdinClosed && m_pending == 0 && m_stdioDone) {
            auto d = m_stdioDone;
            m_stdioDone = nullptr;
            d();
        }
    };
    const auto send = [this, maybeDone](const QJsonObject &o) {
        writeAll(STDOUT_FILENO, compact(o) + '\n');
        --m_pending;
        maybeDone();
    };
    QObject::connect(n, &QSocketNotifier::activated, this, [this, n, send, maybeDone] {
        char buf[65536];
        const ssize_t r = ::read(STDIN_FILENO, buf, sizeof buf);
        if (r < 0 && (errno == EINTR || errno == EAGAIN))
            return;
        if (r <= 0) {
            n->setEnabled(false);
            m_stdinClosed = true;
            maybeDone();
            return;
        }
        m_stdinBuf.append(buf, r);
        qsizetype nl;
        while ((nl = m_stdinBuf.indexOf('\n')) >= 0) {
            const QByteArray line = m_stdinBuf.left(nl).trimmed();
            m_stdinBuf.remove(0, nl + 1);
            if (line.isEmpty())
                continue;
            QJsonParseError pe;
            const QJsonDocument doc = QJsonDocument::fromJson(line, &pe);
            ++m_pending;
            if (pe.error != QJsonParseError::NoError) {
                send(rpcError(QJsonValue::Null, -32700, QStringLiteral("parse error: %1").arg(pe.errorString())));
                continue;
            }
            if (!handle(doc.isArray() ? QJsonValue(doc.array()) : QJsonValue(doc.object()), send))
                --m_pending;
        }
        if (m_stdinBuf.size() > kMaxBody) {
            m_stdinBuf.clear();
            ++m_pending;
            send(rpcError(QJsonValue::Null, -32600, QStringLiteral("message too long")));
        }
    });
}

// ---- entry points -----------------------------------------------------------

int runMcpStdio()
{
    McpServer server;
    server.serveStdio([] { QCoreApplication::exit(0); });
    return QCoreApplication::exec();
}

bool mcpBuiltIn() { return true; }

QString mcpClaudeCommand(const QString &url, const QString &key)
{
    return QStringLiteral("claude mcp add --transport http trebucket %1 --header \"Authorization: Bearer %2\"")
        .arg(url, key);
}

} // namespace tb
