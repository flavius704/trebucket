// SPDX-License-Identifier: EUPL-1.2
#include "cli.h"

#include <QHash>

namespace tb::cli {

namespace {

const char *kOverview = R"(trebucket - game launcher

Usage:
  trebucket                         open the window
  trebucket <command> [options]     run one command and exit
  trebucket kiosk                   full-screen TV front end

Games are referred to by id (e.g. mygame) or by folder path. A version is
written <game>:<version> (e.g. mygame:en); without it the default version
is used.

Library
  list        list the library
  show        all details of one game
  add         add a folder that has a trebucket.json
  new         create trebucket.json in a folder and add it
  remove      forget a game (never deletes files)

Metadata
  get / set   read or change one field of trebucket.json
  edit        apply a JSON merge patch to trebucket.json
  version     add, remove or pick the default version
  validate    check trebucket.json files
  migrate     upgrade trebucket.json files to the current schema
  schema      print the JSON Schema of trebucket.json
  cmdline     print the final command line of a version

Running
  launch      start a game
  running     list running sessions
  stop        stop a running game
  disc        change the disc of a running game
  logs        list or print session logs

Archive mode and Wine
  data        show or reset what a version saved over its archive
  verify      check the layers' hashes and read the archives back
  convert     pack a folder-mode version into a ZIP and switch it to archive mode
  projectile  inspect or apply a projectile, a package that builds a game folder
  lib         shared libraries (a DirectDraw wrapper, a runtime): list, show, remove
  prefix      show or reset a version's Wine prefix
  build       list, remove, prune or rebuild kept builds (keepBuild)
  patch       make a git-style or BPS patch from two files or folders

Launcher
  config      config folder, relative library paths, runners
  profile     the people sharing the library: list, add, remove, use
  sync        the local copy of a shared config folder (offline play)
  remote      play games from another machine's `trebucket serve`
  serve       background daemon: launches, offline sync, HTTP API and MCP
  mcp         Model Context Protocol server (stdio; HTTP via serve)
  kiosk       full-screen front end for a TV (keyboard, gamepads)
  pad         gamepad mappings: show, test, list key names

Global options
  --json      machine-readable output: one JSON document on stdout; errors
              go to stderr as {"error": "<code>", "message": "..."}
  --dry-run   on commands that write: show what would change, write nothing
  --yes       confirm destructive actions (never prompts otherwise)
  --config-dir DIR
              use DIR for the library and settings (also for the window);
              same as $TREBUCKET_CONFIG_DIR
  --profile NAME
              play and keep data as profile NAME for this run (also for the
              window and kiosk); same as $TREBUCKET_PROFILE
  -h, --help  help for a command

Exit codes: 0 ok, 1 error, 2 bad usage (or --yes missing), 3 not found,
4 locked/running, 5 validation failed.

More: trebucket help <command>

trebucket is free software under the European Union Public Licence v1.2
(EUPL-1.2); see the LICENSE file.
)";

const QHash<QString, const char *> &texts()
{
    static const QHash<QString, const char *> t{
        {QStringLiteral("list"), R"(trebucket list [--filter TEXT] [--columns a,b,...]

Lists the library, one row per game. Missing folders are kept and marked.

  --filter TEXT     case-insensitive substring of id, title, developer,
                    publisher, genre, platform, status, year, folder or a
                    custom field; or FIELD=TEXT for one field
                    (e.g. --filter status=playing, --filter custom.region=EU)
  --columns a,b     fields to show (any key of the JSON rows below)

--json: an array of rows:
  [{"id": "mygame", "title": "...", "folder": "/games/mygame",
    "missing": false, "developer": "...", "publisher": "...", "genre": "...",
    "platform": "...", "status": "...", "year": 1996 | null,
    "favourite": false, "versions": ["en", "de"], "defaultVersion": "en",
    "runner": "wine", "source": "archive", "playSeconds": 3600,
    "lastPlayed": "2026-01-01T20:00:00+01:00" | null, "running": false,
    "custom": {...}}]
  A missing game has "missing": true and "id": null. With --columns each row
  has the chosen keys plus "folder" and "missing".

Example:
  trebucket list --filter dos --columns id,title,year
)"},
        {QStringLiteral("show"), R"(trebucket show <game>

All metadata of one game: fields, versions, data dirs, Wine prefix, stats,
paths and whether it is running.

--json:
  {"id", "title", "folder", "file", "inLibrary": true,
   "document": {...trebucket.json...},
   "versions": [{"id", "label", "default": true, "runner", "mode": "folder"|"archive",
                 "source": "/abs/path", "layers"?: [{"type", "path", ...}],
                 "patches"?: [{"path", "strip" | "file" | "skip"}],
                 "dataDirs": [{"path", "exists", "sharedWith": [ids]}],
                 "workRoot", "winePrefix", "winePrefixExists",
                 "stats": {"playSeconds", "launches", "lastPlayed"}}],
   "stats": {...stats.json, or stats.<profile>.json...},
   "profile": "<id>" | null,
   "running": {session, see `running`} | null,
   "paths": {"logs", "cover", "screenshots", "wineSaves"}}
)"},
        {QStringLiteral("add"), R"(trebucket add <folder>

Adds a folder that contains trebucket.json to the library. A folder that is
already in the library is not added twice. Fails with exit 3
(error "no_metadata") if there is no trebucket.json: use `new` instead.
Fails with exit 5 ("duplicate_id") if the id is taken.

--json: {"added": true|false, "id", "folder", "issues": [...]}

Example:
  trebucket add ~/games/mygame
)"},
        {QStringLiteral("new"), R"(trebucket new <folder> --title TITLE [--template wine|dosbox-x|native|custom]
              [--id ID] [--source PATH] [--executable PROG] [--no-keep-build]

Creates trebucket.json in an existing folder and adds the folder to the
library. One version "main" is created from the template:
  native     executable PROG (default: the only *.sh/*.x86_64 found, or ./start.sh)
  wine       wine runner, per-game prefix, win64; executable PROG
             (default: the only .exe found, or game.exe)
  dosbox-x   dosbox-x mounting {root} as C: and running PROG
  custom     executable PROG as is
--source PATH   the game files: a folder (default ".") or a .zip/.7z archive
                (archive mode), relative to the game folder or absolute
--id ID         default: a slug of the title, made unique
--no-keep-build an archive is extracted afresh on every launch (without it
                the version gets "keepBuild": true: see `trebucket help build`)

Check the result with `trebucket cmdline <id>`; change fields with `set`.

--json: {"created": true, "id", "folder", "file", "document": {...}, "issues": [...]}

Example:
  trebucket new ~/games/mygame --title "My Game" --template wine --source mygame.zip --executable GAME.EXE
)"},
        {QStringLiteral("remove"), R"(trebucket remove <game>

Removes the game from the library. Never deletes any file. Fails with exit 4
while the game runs.

--json: {"removed": true, "id", "folder"}
)"},
        {QStringLiteral("get"), R"(trebucket get <game> [<json-path>]

Prints one field of trebucket.json (the whole file without a path). A path is
dot-separated; in arrays of objects a segment matches the element's "id",
otherwise it is an index: versions.en.wine.binary, links.0.url. An id wins
over an index, and may have dots: versions.1.3.label is the version "1.3".
Strings print raw; other values as JSON. Exit 3 ("no_field") if absent.

--json: the value as a JSON document.

Example:
  trebucket get mygame versions.en.executable
)"},
        {QStringLiteral("set"), R"(trebucket set <game> <json-path> <value> [--force]
trebucket set <game> <json-path> --delete

Changes one field of trebucket.json. The value is parsed as JSON if it can be
(numbers, true/false/null, "quoted", {...}, [...]), else used as a string.
Missing objects on the path are created; "+" as the last segment appends to
an array. The file is validated first: exit 5 ("validation_failed") and
nothing is written if it would be invalid, unless --force.

--json: {"game", "file", "changed": true, "diff": [{"path", "old", "new"}], "issues": [...], "dryRun"?}

Examples:
  trebucket set mygame versions.en.wine.binary /opt/wine-9/bin/wine
  trebucket set mygame year 1996
  trebucket set mygame versions.en.arguments '["-nointro"]'
  trebucket set mygame versions.en.exclude.+ '*.log'
  trebucket set mygame custom.region --delete
)"},
        {QStringLiteral("edit"), R"(trebucket edit <game> --patch FILE|- [--force]

Applies a JSON merge patch (RFC 7396) to trebucket.json: objects merge, null
deletes a key, arrays are replaced whole. "-" reads the patch from stdin.
Validated like `set`.

--json: same as `set`.

Example:
  echo '{"genre": "strategy", "status": "playing", "year": null}' | trebucket edit mygame --patch -
)"},
        {QStringLiteral("version"), R"(trebucket version add <game>:<new-id> [--from VERSION] [--label L] [--patch FILE|-]
                      [--no-keep-build]
trebucket version remove <game>:<version>
trebucket version default <game>:<version>

add      copies VERSION (default: the default version) under a new id, with
         its own data dir; --patch is merged into the copy. An archive-mode
         copy gets "keepBuild": true unless VERSION says either way or
         --no-keep-build is given
remove   removes a version (not the last one); its data dir is kept on disk
default  makes it the version started by default

--json: same as `set`, plus "version" (and "keptDataDirs" for remove).

Example:
  trebucket version add mygame:de --label Deutsch --patch - <<<'{"source":{"path":"mygame-de.zip"}}'
)"},
        {QStringLiteral("validate"), R"(trebucket validate [<game>|<folder>|--all]

Checks trebucket.json against the schema, plus: unique ids, defaultVersion,
sources and archives, executables, pre/post programs, placeholders, globs,
external paths, Wine options, data dir sharing. Without an argument all
library games are checked. A folder outside the library can be checked too.
Exit 5 if any game has errors (warnings do not fail).

--json: {"ok": true, "games": [{"id", "folder", "ok",
          "issues": [{"level": "error"|"warning", "path", "message"}]}]}
)"},
        {QStringLiteral("migrate"), R"(trebucket migrate <game>|--all [--dry-run]

Rewrites trebucket.json in the current schema (the "schema" key). Files
with an older schema are read fine - they are upgraded in memory, and any
change trebucket saves writes the current schema - so this is only needed
to bring files up to date in one go, e.g. before sharing them. `validate`
warns about files that need it. A file with a newer schema than this
trebucket knows is refused everywhere (exit 5): update trebucket instead.

--json: {"ok", "schema": <current>, "migrated": <count>, "games": [{"id",
          "folder", "file", "from", "to", "changed", "notes": [...],
          "written", "error"?}], "dryRun"?}
)"},
        {QStringLiteral("schema"), R"(trebucket schema

Prints the JSON Schema (draft 2020-12) of trebucket.json. Always JSON.
)"},
        {QStringLiteral("cmdline"), R"(trebucket cmdline <game>[:<version>]

Prints the final command with placeholders expanded, as shell lines: cd, the
exported variables, pre commands, the command, post commands. In archive mode
{root} is a fresh work dir per launch, shown as a pattern. Exit 5 if the
command cannot be built (e.g. empty executable).

--json: {"game", "version", "mode", "root", "workingDir", "argv": [...],
         "env": {"NAME": "value"}, "pre": [[...]], "post": [[...]],
         "data"?, "winePrefix"?, "wineserver"?, "errors": [...], "warnings": [...]}
  "env" holds only the variables set on top of the launcher's environment.
)"},
        {QStringLiteral("launch"), R"(trebucket launch <game>[:<version>] [--wait | --detach | --foreground] [--events] [--update] [--players A,B] [--network=on|off]

Starts a game. Exit 4 ("running") if a version of the game already runs.
- If the trebucket window is open, the launch is handed to it and the command
  returns at once (--wait: waits for the end of the session).
- Otherwise the command supervises the session in the foreground until the
  game and all its child processes have ended and archive-mode data is saved
  (processes.waitFor and processes.ignore in trebucket.json adjust when that
  is: a game handed to an already running launcher, a helper left behind).
  Ctrl+C stops the game cleanly (a second Ctrl+C kills it).
  --detach starts that supervisor in the background and returns once the
  game runs (with the window open it is handed over as usual); stop it with
  `trebucket stop`.
--foreground  never hand over to the window.
--events      print each progress event as a JSON line instead.
--update      a remote game (`trebucket help remote`): fetch what changed on
              the server first. Without it the version here is played (its
              files are fetched only the first time).
--players     who plays a game with "isMultiplayer": "split", in order, by
              profile id or name; at most its "maxPlayers". Their pads are
              the ones `trebucket pad assign` gave them. Saves and play time
              stay with the profile in use. Without it the game is played
              alone: every pad plays, as player 1's mapping.
--network     on|off: this launch's network, over "network" in trebucket.json
              (`trebucket help config`, game-network). off cuts the game off
              the internet and the LAN. on lifts `config game-network block`
              only with `config game-network-override on`. --dry-run says what
              the launch would get.

Events: {"event": "status"|"progress"|"running"|"checkpoint"|"warning"|"error"|"ended", ...}

--json (when the session ended):
  {"event": "ended", "ok": true, "game", "gameFolder", "version",
   "started": true, "log", "playSeconds", "exitCode" | "signal", "stopped",
   "saved": {"changed", "new", "deleted", "reverted", "checkpoints"},   (archive mode)
   "error"?, "message"?, "warnings"?}
  "error" codes include not_found, locked, recovery_failed, save_failed.
--json (--dry-run): {"game", "version", "network": bool, "networkWhy", "dryRun": true}
--json (handed to the window, or --detach):
  {"launched": true, "via": "gui"|"detached", "game", "version", "supervisor", "pid"?, "log"?}
)"},
        {QStringLiteral("running"), R"(trebucket running

Lists running sessions (started from the window or the CLI).

--json: [{"pid" (supervisor), "gameFolder", "game", "title", "version",
          "profile"?, "state": "preparing"|"running"|"saving", "started", "log"}]
)"},
        {QStringLiteral("stop"), R"(trebucket stop <game>[:<version>] [--timeout SECONDS]

Stops a running game like the window's Stop: the supervisor ends the game
(wineserver -k for Wine; then SIGTERM, SIGKILL after 5 s), saves the data
and exits. Waits up to --timeout seconds (default 30) for that.
Exit 3 ("not_running") if it does not run; 1 ("timeout") if still running.

--json: {"game", "version", "supervisor", "stopped": true}
)"},
        {QStringLiteral("disc"), R"(trebucket disc <game>[:<version>] [next | previous | eject | N] [--drive LETTER]

Changes the disc while the game runs, like the window's and the kiosk's
Change disc. Without a target, lists the drives and their discs, with * at
the one in the drive.

next, previous   the drive's next or previous disc, round its list (from an
                 empty drive: the first or the last)
eject            leaves the drive empty
N                disc N of the version's discs, as in {discN}

--drive picks the drive when the version has several (default: the drive of
disc N, else the first). Under Wine a change empties the drive for 2 s
first, as a real tray does, then puts the disc in; the game sees the new
volume label and files. DOSBox-X reads the images itself: change the disc
there (Ctrl+F4, which a pad mapping can press).
Exit 3 ("not_running", "no_discs"); 1 ("disc_change_failed").

--json: {"game", "version", "runner", "changeable",
         "drives": [{"letter", "inserted": N | null | "unknown",
                     "discs": [{"number", "name"}]}], "message"?}
)"},
        {QStringLiteral("data"), R"(trebucket data <game>[:<version>] [--list | --diff | --reset]

Archive mode only. Shows what the version's data dirs hold over the archive.
--list    (default) files saved and paths deleted
--diff    also compares with the archive: new, changed, same, deleted
--reset   moves each data dir to <dir>.bak-<date> (needs --yes; the game
          then starts from the plain archive again). Data dirs shared with
          other versions are reset for them too: see "sharedWith".

A version's patches are applied when the work dir is built, so --diff
compares with the unpatched archive: a file a patch changed shows as
changed only if the game saved over it.

--json (list/diff): {"game", "version", "profile": "<id>" | null,
          "dirs": [{"path", "exists", "sharedWith": [ids]}],
          "items": [{"path", "dir", "deleted", "type": "f"|"d"|"l", "size", "status"?}]}
--json (reset): {"game", "version", "profile", "reset": true, "moved": [{"dir", "backup"}]}
       (with --dry-run: "reset": false, "wouldMove": [{"dir", "sharedWith"}])
)"},
        {QStringLiteral("verify"), R"(trebucket verify <game>[:<version>] [--store [--force]]
trebucket verify --all

Archive mode. For every layer:
  - archives: the sha256 of the archive file, compared with sha256, and a
    read of every entry (ZIP CRCs are checked);
  - archives and folders: the content hash, compared with contentHash.
The content hash covers the files the layer contributes (after strip,
include and exclude): SHA-256 over "path\0<sha256 of the file>\n" lines
sorted by path. A repack (other compression, order, timestamps) keeps it,
so an archive whose sha256 changed but whose files did not is reported as
"repacked" and still passes.

Exit 5 on a mismatch or a broken archive. --store writes missing hashes into
trebucket.json, and updates the sha256 of a repacked archive; --force also
overwrites hashes that do not match. Other versions that use the same
archive or folder get the same hashes in the same run (the content hash
only where strip, into, include, exclude and encoding are the same too),
unless they hold a different value of their own.

--json: {"game", "version", "type", "path", "archive",
         "sha256": "..." | null, "expected": "..." | null,
         "match": true|false|null, "contentHash",
         "expectedContentHash": "..." | null, "contentMatch": true|false|null,
         "repacked": false, "test": {"ok", "files", "bytes", "error"} | null,
         "ok": true, "stored": false, "alsoStoredFor": ["<version>", ...]}
  For a layers version the per-layer objects (with "layer": index) are in
  "layers": [...], next to "ok" and "stored".

--all checks every archive-mode version of every library game, one line
each, and reads an archive shared by several versions only once. It only
reads: --store still takes one version at a time. Versions without stored
hashes pass (there is nothing to compare) and are counted as unpinned.
Exit 5 if any version fails.
  --json: {"ok", "checked", "failed", "unpinned", "versions": [{"game",
           "version", "ok", "pinned", "problems"?: [...], "layers": [{"layer",
           "path", "ok", "repacked", "pinned"}]}]}
)"},
        {QStringLiteral("prefix"), R"(trebucket prefix <game>[:<version>] [--path | --reset [--force]]

Wine versions. Shows the prefix (path, whether it exists, whether trebucket
created it, which versions use it). --path prints only the path.
--reset deletes the prefix (needs --yes); it is created again on the next
launch. Save dirs linked out of the prefix (wine.saveDirs) are kept.
Prefixes trebucket did not create need --force.

--json: {"game", "version", "prefix", "exists", "managed", "usedBy": [ids], "reset"?}
)"},
        {QStringLiteral("profile"), R"(trebucket profile [list]
trebucket profile add NAME [--id ID] [--admin] [--password-stdin] [--local]
trebucket profile remove NAME --yes
trebucket profile rename NAME NEW-NAME
trebucket profile passwd NAME [--clear]
trebucket profile admin NAME [--off]
trebucket profile use NAME | --clear

--local adds a guest, for someone at this screen: no password, never an
admin, and no way in from anywhere else (no sign-in over HTTP or MCP, no
remote library). It cannot be the first profile.

Profiles let several people share one library, each with their own saves.
They are listed in <config dir>/profiles.json, which moves with
`config dir`; without that file (or with none in it) there are no profiles
and everyone shares the data, as before.

With profiles:
  - archive-mode data dirs are per profile: data/<version>/<id>/, or where
    {profile} is written in `data` and `dataRules` dirs;
  - play time is in stats.<id>.json and screenshots in Screenshots/<id>/
    ({profile} in screenshotsDir; a screenshots dir inside a data dir is
    the profile's copy of it);
  - {profile} in arguments, env values and other launch fields is the id,
    and the game gets $TREBUCKET_PROFILE;
  - each profile runs one version of a game at a time, and different
    profiles can play the same game on different machines at once; one
    machine runs one session of a game. Folder-mode versions keep one lock
    for everyone (the folder is shared).
Which profile a machine uses is local: `profile use` stores it in
~/.config/trebucket/trebucket.conf (never in a moved config dir).
--profile NAME or $TREBUCKET_PROFILE override it for one run. With one
profile it is used without asking; with more, launching and `data` need
one picked.

add       NAME is shown; the id (folders, files) is made from it unless
          --id is given, and never changes. The first profile is an admin
          and gets the data everyone used so far (moved into its dirs;
          refused while any game runs). --password-stdin reads a password
          (without echo on a terminal).
remove    The last profile's data moves back to the shared layout; any
          other's stays on disk. Refused while the profile plays a game, and
          for the only admin while others remain.
rename    Changes the name only.
passwd    Reads a new password from stdin; --clear removes it. Passwords
          are stored as salted PBKDF2-SHA256 hashes and are used only by
          remote clients.
admin     Makes a profile an admin (--off: no longer one). Admins will be
          the ones allowed to change the library over the network.
use       Picks this machine's profile; --clear forgets the choice.

--json: list {"profiles": [{"id", "name", "admin", "password": bool,
        "current": bool}], "current": id|null, "source":
        "pinned"|"env"|"setting"|"only"|"", "error": str|null, "file"};
        the others {"id", "name", "admin", "password", "current",
        "moved": ["from -> to"], "notes"?, "errors"?, "dryRun"?};
        use {"profile": id|null, "file"}
)"},
        {QStringLiteral("config"), R"(trebucket config
trebucket config dir [DIR | --reset] [--use-existing | --replace]
trebucket config relative-paths [on|off]
trebucket config work-root [DIR | --reset]
trebucket config build-expiry [DAYSd | WEEKSw | MONTHS | never]
trebucket config game-network [allow|block]
trebucket config game-network-override [on|off]
trebucket config runner [NAME [PATH] | NAME --delete]
trebucket config extractor [.EXT [-- COMMAND...] | .EXT --delete]
trebucket config code-execution [forbid --yes]

Without arguments: where the library and settings are, the runners, the
extractors and the state of `trebucket serve`.

All settings (runners, extractors, archive/workRoot, archive/buildExpiryDays,
network/blockGames, network/allowGameOverride, window layout, logs/keep, library/relativePaths) are in <dir>/trebucket.conf next to
<dir>/library.json. With the default dir that is
$XDG_CONFIG_HOME/trebucket/trebucket.conf; with another dir, that file
holds only this machine's own settings: the pointer (config/dir), the
profile playing here (config/profile), `trebucket serve`'s (serve/*, see
`trebucket help serve`) and security/codeExecution.

config dir DIR
  Moves the library and all settings to DIR, which can be on a USB disk or
  a share. DIR is created; the current files are copied there (and left in
  place) and the default settings file points to DIR from then on. If DIR
  already holds a trebucket config, --use-existing switches to it as it is
  and --replace overwrites it. --reset goes back to the default dir in the
  same way. The window reloads at once. $TREBUCKET_CONFIG_DIR (and
  --config-dir) override the pointer for one run. profiles.json is copied
  along; this machine's profile choice stays where it is.
config relative-paths on|off
  Store game folders in library.json relative to the config dir, so a
  config dir moved with the games (e.g. one disk) keeps working. The
  library is rewritten at once. Relative entries are always understood.
config work-root [DIR | --reset]
  Where archive-mode versions build their work dirs and keep their builds
  (a version's own "workRoot" wins). DIR is created; --reset goes back to
  the default, $XDG_CACHE_HOME/trebucket/run. Kept builds under the old
  root are left there; the next launch builds again under the new one.
  Without DIR: prints the work root in use.
config build-expiry [DAYSd | WEEKSw | MONTHS | never]
  Kept builds (see `trebucket help build`) not launched on this machine for
  this long are removed at the next launch, window or kiosk start, or
  `trebucket build prune`: 14d is 14 days, 2w two weeks, a bare number is
  months (3 = 91 days), 1y a year. never or 0 (the default) never removes
  them. Stored as archive/buildExpiryDays; an older config's
  archive/buildExpiryMonths is still read.
config game-network allow|block
  block: every game starts cut off the network, the internet and the LAN
  alike. It gets a network namespace of its own with only loopback in it
  (127.0.0.1 still works, for a game that talks to itself); trebucket, the
  prefix setup, pre and post programs and the rest of the system keep the
  network. Against telemetry and phoning home, not a sandbox: the game can
  still reach programs outside through local sockets (X, Wayland, audio,
  D-Bus). It needs unprivileged user namespaces (CONFIG_USER_NS and
  CONFIG_NET_NS); where the system does not allow them, a game does not
  start at all rather than start connected. Under Wine, a wineserver of the
  prefix still running with the network is stopped first (Wine opens the
  sockets in it). allow (the default) leaves the network to the games.

  A game or version can say for itself in trebucket.json: "network": false
  cuts it off whatever this setting is (a game that phones home);
  "network": true asks for the network, which lifts block only with
  game-network-override on. A version's over its game's; `launch
  --network=on|off` over both, for one launch. The session log says which
  one counted (the "network: ..." line).
  --json: {"gameNetwork": "allow"|"block"}
config game-network-override on|off
  on: with game-network block, a game or version saying "network": true
  (or `launch --network=on`) still reaches the network. off (the default):
  block holds for all of them. "network": false applies either way.
  --json: {"gameNetworkOverride": bool}
config runner NAME PATH
  Maps a runner name to a program. wine.binary (default
  "wine") and executables or pre/post programs without a '/' are looked up
  here first, then in PATH. For wine PATH may be a wine/Proton build
  folder. Example: trebucket config runner wine /etc/eselect/wine/bin/wine
config extractor .EXT -- COMMAND ARG...
  An outside program that unpacks archive layers whose file name ends in
  .EXT, for formats trebucket does not read itself (it reads .zip, .7z and
  what libarchive knows). A layer's own "extractor" in trebucket.json wins
  over it, and a layer path with a set extension defaults to type
  archive. In the arguments {in} is the layer file, {out} an empty folder
  the program fills (required) and {gamedir} the game folder; they can be
  part of an argument (-o{out}). The program runs without a shell, in the
  game folder, at build time; a program name without a '/' is looked up as
  a runner first, then in PATH. Its output goes to the session log; a
  non-zero exit or an empty {out} fails the launch. What it leaves in {out}
  is then laid over the work dir like a folder layer (strip, into,
  include and exclude apply), moved rather than copied. verify checks such
  a layer's sha256 only: its files are known only once the program has run.
  The longest matching extension wins (.tar.paq over .paq). Without a
  command: prints the one set; without .EXT: lists them. --delete removes
  one. Examples:
    trebucket config extractor .rar -- unrar x -idq {in} {out}/
    trebucket config extractor .zpaq -- zpaq x {in} -to {out}
config code-execution [forbid --yes]
  Shows the setting, or forbids code execution on this machine. Forbidden,
  trebucket starts nothing: no game, runner, pre or post program, external
  tool or browser, from any of its faces. (It still runs itself: `serve
  start`, MCP, sync.) What it does still: serve games over HTTP and take
  saves. Over MCP only what reads is left; a request that names a file
  inside a config folder gets 403, and trebucket.json is out of reach of
  the data routes at all times. For a machine that only hands out games:
  a stolen password or key then gives away what trebucket holds, not a way
  to run programs. One more wall on the LAN, not a reason to open a server
  to the internet.

  One way: nothing in trebucket can allow it again, including this command.
  Allowing takes setting codeExecution=allow by hand in the [security]
  group of $XDG_CONFIG_HOME/trebucket/trebucket.conf. Any other value there,
  or a file that cannot be read, is forbidden. A game already running is
  left to run.

  --json: {"codeExecution": "allow"|"forbid", "file"}

--json: {"dir", "source": "default"|"pointer"|"env", "defaultDir",
         "library", "settings", "localSettings", "relativePaths",
         "workRoot", "buildExpiryDays", "gameNetwork", "gameNetworkOverride", "codeExecution",
         "runners": {name: path},
         "serve": {"running", "url", "http", "listen", "hasKey",
                   "trustedProxies", "tokenDays", "sessions", "autostart"}}
)"},
        {QStringLiteral("mcp"), R"(trebucket mcp
trebucket mcp key [--new [--yes]]

A Model Context Protocol server, so an AI assistant can use the launcher.
Each tool runs this CLI with --json.
  read:   list, show, get, schema, validate, cmdline, running, logs, data,
          prefix, build_list, config, help
  write:  new, add, set, edit, version, verify, launch, stop, build_prune,
          build_rebuild (build rebuild --detach)
          (dryRun: true previews; trebucket.json changes are validated first)
  destructive, refused without yes: true:
          remove, data_reset (data --reset), prefix_reset (prefix --reset),
          build_remove (build remove)
  one way: forbid_code_execution, needs yes: true (see `help config`)

With code execution forbidden only what reads is left, the data and
verify without store or force, and games are named by id, never by path.

`trebucket mcp` speaks JSON-RPC on stdin/stdout, which also works across
machines:  claude mcp add trebucket -- ssh HOST trebucket mcp

Over HTTP, `trebucket serve` answers POST /mcp, for the admin key or an
admin profile (see `trebucket help serve`):
  claude mcp add --transport http trebucket http://127.0.0.1:7480/mcp \
      --header "Authorization: Bearer <key>"
mcp key is `serve key`.
)"},
        {QStringLiteral("serve"), R"(trebucket serve [--listen HOST:PORT | --no-http] [--no-sessions] [--quiet]
trebucket serve status
trebucket serve start | stop
trebucket serve autostart [on|off]
trebucket serve key [--new [--yes]]
trebucket serve key --ha [--new [--yes] | --delete]
trebucket serve set http|sessions on|off
trebucket serve set listen HOST:PORT
trebucket serve set trusted-proxies ADDR[,ADDR|CIDR...]
trebucket serve set token-days DAYS
trebucket serve set NAME --delete

The launcher's background daemon, one per user and machine. Run in a
desktop session it takes over from the window and the kiosk: it takes the
launches of the CLI (sessions), keeps the local copy of a shared config
folder in sync, and serves HTTP. Without a desktop (a NAS, built without
the GUI) it is the library server. It runs until stopped (SIGTERM, SIGINT)
and applies changed settings at once; running games are not stopped with
it. dist/ has an XDG autostart file, an OpenRC script and a systemd user
unit.

Settings (serve/*) belong to this machine: they are kept in the local
settings file even with a config folder elsewhere, and are read from the
old mcp/* settings until set.
  http             serve HTTP (default off)
  listen           HOST:PORT (default 127.0.0.1:7480); HOST is an address,
                   localhost or * (every interface); --listen overrides it
                   for one run and turns HTTP on
  sessions         take launches (default on); --no-sessions for one run
  key              the admin key: 32 random bytes, shown by `serve key`;
                   --new makes one (replacing it needs --yes and locks out
                   its clients)
  haKey            the Home Assistant key (tbh_…), `serve key --ha`: the
                   library (with this machine's remote games), sessions,
                   covers and /api/v1/control only; --delete drops it
  trusted-proxies  addresses or CIDRs of reverse proxies whose
                   X-Forwarded-For names the client (sign-in throttling,
                   the access log); a bad entry trusts none
  token-days       days a sign-in token (POST /api/v1/login) lasts, 0 to
                   3650 (default 0, never). It counts from the moment the
                   token was made, so a change reaches those already out.
                   The expired get 401 and sign in again with the password;
                   a token cannot renew itself. The admin key does not expire

This is a server for the LAN. HTTP is plain, and trebucket does no
encryption. Don't open it to the internet, not even behind a reverse proxy
with HTTPS: a launcher runs programs, so a stolen password or key means
code running on this machine. Play away from home over a VPN instead.
`trebucket config code-execution forbid` makes a machine that only hands
out games start nothing at all (see `trebucket help config`).

Every route but the status needs
"Authorization: Bearer <key>" (admin) or HTTP Basic with a profile's name
and password (`trebucket profile passwd`), or the Home Assistant key (only
the routes marked HA); profiles without a password
cannot sign in over the network. 10 failed sign-ins in 10 minutes from one
client get 429 until the window passes, except for a sign-in already proven;
so do more than 20 unproven password checks in 10 seconds, from all clients
together. A request that is not GET or HEAD with an Origin header gets 403:
this API is not for web pages. At most 256 connections, 32 per client (a
/64 for IPv6); more get 503.
  GET  /api/v1/status              no sign-in: version, what is served,
                                   codeExecution (allow or forbid)
  GET  /api/v1/me                  who is signed in
  POST /api/v1/login               a sign-in token and, with token-days,
                                   when it expires: {"token", "expires"}
  GET  /api/v1/library             the games (as `list --json`), as that
                                   profile; ETag
  GET  /api/v1/games/ID            one game (as `show --json`); ETag
  GET  /api/v1/games/ID/cover      the cover image; ETag
  GET  /api/v1/sessions            {"sessions": [...]}: the games running here
  POST /api/v1/games/ID/launch     {"version"?}: launch here, as that
                                   profile (needs sessions on); 202; 403
                                   code_execution_forbidden if forbidden
  POST /api/v1/games/ID/stop       admin, or the profile that launched it
  POST /mcp                        MCP (the admin key or an admin profile)
The library, games/ID, games/ID/cover, sessions and me are open to the
Home Assistant key too. The control routes are for the keys and admin
profiles; they reach the front end in use here (the kiosk or the window),
and without one their POSTs get 409 no_frontend:
  GET  /api/v1/control/state       {"frontend": its state or null,
                                   "sessions", "codeExecution", "version"}
  GET  /api/v1/control/events      ?after=SEQ&wait=SECONDS (up to 25): a
                                   long poll, {"seq", "events": [{"seq",
                                   "event"}]}; without after, or one too
                                   old, at once with "reset": true, "state"
  GET  /api/v1/control/stats       ?profile=ID: play time, games played,
                                   the last one, per game
  POST /api/v1/control/CMD         a JSON object; CMD is launch {"game",
                                   "version"?, "profile"?, "update"?}, stop,
                                   pause {"paused"?}, key {"key"}, volume
                                   {"level"?, "step"?, "muted"?}, output
                                   {"name"}, power {"action": suspend,
                                   reboot or poweroff; refused while a game
                                   runs}, profile {"profile"}, disc
                                   {"target", "drive"?}
While HTTP listens beyond this machine and avahi-publish-service is
installed, serve announces itself over mDNS as _trebucket._tcp (Home
Assistant finds it).
Errors: {"error": {"code", "message"}} with the HTTP status.

serve status   whether it runs, its HTTP address and errors, the settings
serve start    starts it in the background (output to serve.log in the
               runtime dir); stop stops it
serve autostart on|off
               the XDG autostart entry (~/.config/autostart)

--json: status {"running", "url", "http", "listen", "hasKey", "hasHaKey",
        "announced", "trustedProxies", "tokenDays", "sessions", "autostart", "daemon": {"pid",
        "started", "version", "configDir", "mcp", "http": {"enabled",
        "listen", "listening", "hasKey", "hasHaKey", "announced",
        "trustedProxies", "error"?,
        "proxyError"?}, "sessions": {"enabled", "listening", "error"?},
        "localCopy"}|null}; start: the daemon object; stop {"stopped": pid};
        autostart {"autostart", "file"}; key {"key", "new", "listen",
        "ha"}; key --ha --delete {"deleted"};
        set: as status without "daemon"
)"},
        {QStringLiteral("build"), R"(trebucket build list
trebucket build remove <game>[:<version>] [--force]
trebucket build remove --all --yes [--force]
trebucket build prune [--dry-run]
trebucket build rebuild <game>[:<version>] [--detach]

An archive-mode version with "keepBuild": true keeps its work dir between
launches, as <work root>/<game>@<version>, and rebuilds it only when a
source changes: a layer or patch changed, added, removed or reordered, or
the settings that shape the build (layers' paths, strip, into, include,
exclude, encodings, limits, external paths, data dirs). Sizes and mtimes
are compared first and only a file whose hash differs counts as changed. A
folder layer tracks the files it contributes, or only those matching its
"track" globs. Saved data is handled as always: changes go to the data dirs
during play and at exit, and saves made elsewhere are copied into the
build before the game starts. If a source is missing, the old build is
launched with a warning.

Next to each build: <dir>.build.json (what it was built from, when it was
built and last launched), <dir>.manifest and <dir>.origin.

list     every kept build in the work roots, with its status: current,
         changed (sizes or dates differ; the next launch hashes them),
         outdated (rebuilt on the next launch), sources-missing,
         incomplete, running, unsaved (a session ended without saving; the
         next launch saves it), not-kept (keepBuild is off now), moved (the
         version's work root changed), orphan (game or version gone)
remove   deletes one game's builds (or one version's), or with --all every
         build. Never one in use; --force also removes a build holding
         changes a crashed session did not save
prune    removes builds not launched for archive/buildExpiryDays days
         (0 = never, the default; see `trebucket config build-expiry`).
         Launches, the window and the kiosk do this too
rebuild  builds it now, without starting the game; --detach returns at once

--json (list): {"builds": [{"dir", "root", "game", "title", "gameFolder",
          "version", "status", "bytes", "built", "lastLaunch", "running",
          "notes"}], "bytes", "roots", "expiryDays"}
--json (remove): {"removed": [dir...], "bytes", "failed": [{"dir", "message"}]}
--json (prune): {"days", "removed": [dir...], "kept": ["dir: why"...], "bytes"}
--json (rebuild): the supervisor's "ended" report, with "built": true;
          with --detach {"building": true, "game", "version", "supervisor",
          "dir", "log"} as soon as it has started

Example:
  trebucket config build-expiry 14d
)"},
        {QStringLiteral("kiosk"), R"(trebucket kiosk [--windowed]
trebucket kiosk volume [up|down|mute] [--json]

A full-screen front end for a TV: big cover tiles, a page per game, launch
and stop. A side menu (Esc, or Left from the first column) has three
buttons at the top (Up from its first entry, Left/Right between them):
power (sleep, restart, power off through logind or elogind when allowed,
each asking first; quit the kiosk), settings and search; then all games,
recently played, favourites, the last search and one entry per platform
(the games' "platform"; "Windows / Linux" lists a game under both).
It is driven by the keyboard or a gamepad:
  grid      arrows move, Enter opens a game, S stops a running one,
            F marks a favourite, / searches, Tab/Shift+Tab next/previous
            section, +/- fewer/more covers in a row, P picks who plays
            (with profiles), Esc the menu
  game      Up/Down pick (a version to play, favourite, about the game,
            screenshots, manuals and other links), Enter does it,
            Left/Right previous/next game, S stop, F favourite, Esc back
  search    an on-screen keyboard; a real keyboard just types. Enter keeps
            the result, Esc puts back what was shown before
  settings  Up/Down pick, Left/Right change a value; profiles (play as,
            add, rename, remove), covers in a row, order, titles under the
            covers, games that cannot run here, clock; reload the library,
            Bluetooth, network, apply a projectile, sync now (local copy)
  bluetooth the adapter on/off (Left/Right), the connected and paired
            devices (Enter: connect, disconnect, forget) and a search for
            new ones (Enter on one pairs it; the kiosk shows the code to
            compare, or asks for a PIN). BlueZ on the system bus; a gamepad
            that pairs is offered to a profile. Esc back to the settings
  network   whether the internet answers, Wi-Fi on/off (Left/Right), the
            networks in reach (Enter: connect, or disconnect, a new
            passphrase and forget, on any network; the passphrase typed
            first on the on-screen keyboard, then handed to NetworkManager
            or iwd, asked again when it is not accepted), a hidden network,
            each Wi-Fi, cable and mobile device with its connection,
            signal, speed, addresses, gateway and hardware address, and the
            name servers (Enter: one's own, NetworkManager only). From
            NetworkManager, else iwd, else the kernel (read only). Esc back
            to the settings
  anywhere  F5 reloads the library, Ctrl+Q quits, Ctrl+Alt+Up/Down
            louder/quieter, Ctrl+Alt+M mute (the volume keys too)

A gamepad (SDL3; PlayStation names, the same places on other pads):
  Cross Enter, Circle Esc, Square S, Triangle F, Options the menu,
  Share/Create search, d-pad and left stick the arrows (held, they
  repeat), L1/R1 previous/next game or section, L2/R2 more/fewer covers
  in a row. On the keyboard: Cross types, Square deletes, Triangle a
  space, Options done. Manuals, notes and screenshots open full screen:
  Up/Down scroll, Left/Right page (or picture), L2/R2 zoom a PDF.
  Hold PS for the volume: d-pad Up/Down louder/quieter (held, they
  repeat), Left mutes; the game does not see those d-pad presses.
  Press and let go of PS while a game is in front to bring the kiosk back
  with a menu:
  back to the game, save or load a state (save states), stop it, or stay
  in the kiosk; Circle goes back to the game. Gamepads are read only while one is connected; a new one is noticed
  through /dev/input.
  A DualShock 4 or DualSense needs access to its hidraw node for the PS
  button and Bluetooth: run share/trebucket/udev/install-gamepad-rules.sh
  as root once (it installs a udev rule; --group GROUP for a box without
  elogind/logind).

It is an ordinary X11 or Wayland window, so it runs in any session: a
window manager set up for it (dwm, dwl, sway...) or on top of a full
desktop. It shows games that can be played (folder and trebucket.json
readable, at least one version).

The settings and favourites are kept in the config folder, so they follow
a shared one: kiosk.json, or kiosk.<profile>.json for each profile (the
first profile added takes over kiosk.json). PDF manuals need a build with
Qt PDF (cmake -DTREBUCKET_PDF=ON, found at build time); without it, and for
web links, the game's page lists them but cannot open them.

Like the window, it takes over launches from the command line
(trebucket launch, the MCP server), so a game started over ssh appears on
the TV with its progress. Only one of the two can do that at a time.

--windowed  a 1280x720 window instead of full screen (for trying it out)

Volume: the default audio output, through wpctl (PipeWire) or else pactl
(PulseAudio, pipewire-pulse), in steps of 5% up to 100%; a step unmutes. A
bar at the top of the screen shows the level, over a game too. The keys
and PS + d-pad work while a game is in front, whatever runs it:
  X11      Ctrl+Alt+Up/Down/M are taken for the whole screen
  Wayland  through the desktop portal's global shortcuts, once the
           desktop has given them (KDE lists them under trebucket in its
           shortcut settings, to be assigned once; the kiosk says so on
           stderr), else read from the keyboards in /dev/input (needs
           read access to them, e.g. the input group)
The bar over a game needs X11, or on Wayland a compositor with the layer
shell (KDE, sway, Hyprland and the other wlroots ones; not GNOME), and a
build with LayerShellQt; otherwise the volume changes without it.
`trebucket kiosk volume` does the same from a script or over ssh and
prints the level (no step: only reads it); it needs a running kiosk.

While the kiosk is in front, a game's gamepad mapping (trebucket pad) is
paused, so the pad drives the kiosk. Any pad drives it, and the PS button
of any pad brings up the menu of the running game; pressed again it goes
away. A split game first asks who plays: each pad joins with its ✕, picks
a profile with ←→, Options starts, □ plays alone. In its PS menu a pad can
be moved to another player, when the battery runs out. A version with
"saveStates" (or a library of it with them) can save and load its states
there, and "pauseKeys" pause the game while the menu is up; see
docs/trebucket-json.md.

Only in builds with the kiosk (cmake -DTREBUCKET_KIOSK=ON); gamepads need
-DTREBUCKET_SDL=ON too.
)"},
        {QStringLiteral("pad"), R"(trebucket pad keys
trebucket pad show <game>[:<version>]
trebucket pad defaults
trebucket pad test [<game>[:<version>]]
trebucket pad list
trebucket pad assign <pad> <profile>
trebucket pad unassign <pad>

A game can turn its gamepad into keyboard and mouse: "gamepad" in its
trebucket.json, per game and per version, on top of its runner's default
in <config dir>/gamepad.json ({"runners": {"wine": {...}}}) and the
"gamepad" of the shared libraries it takes (lib.json). Only games with a
"gamepad" value (even {}), or a library that has one, are mapped; a
version turns it off with "gamepad": false. Launches from the window, kiosk and command line all
apply it: a helper started with the game types through /dev/uinput
(dist/udev/install-gamepad-rules.sh gives access) and hides the real pad
from the game unless "passthrough": true. Buttons, layers (hold a button
for another set), turbo, toggles, sticks as mouse, wheel or keys; see
trebucket schema and docs/trebucket-json.md.

keys      the button names and every key, mouse button and wheel name
show      the merged mapping of each version (or one)
defaults  where the runner defaults are and what they say
test      prints what the pads do; with a game, what its mapping would
          type and move instead (nothing is sent). Ctrl+C quits. Needs a
          build with -DTREBUCKET_SDL=ON.
list      the pads connected and the ones assigned, with their owners
assign    gives a pad (a key from `list`) to a profile: it plays for that
          player in split games, also in one that is running. A pad has one
          owner; other games ignore this and any pad plays for the profile
          in use.
unassign  gives it to nobody

A split game ("isMultiplayer": "split", "maxPlayers": N) can give each
player "playerNMapping" on top of the "gamepad" levels: keys and mouse
shared by all, or "virtualPad": true for a pad of their own that the game
sees, which stays when the real pad behind it changes.

--json (keys): {"buttons": [...], "keys": [...]}
--json (show): [{"version", "mapped", "gamepad"}]
--json (defaults): {"path", "defaults"}
)"},
        {QStringLiteral("logs"), R"(trebucket logs <game>[:<version>] [--last]

Lists session logs, newest first (all versions unless one is given).
--last prints the newest log.

--json: [{"path", "version", "size", "modified"}]
--json --last: {"path", "content"}
)"},
        {QStringLiteral("lib"), R"(trebucket lib [list]
trebucket lib show NAME [VERSION]
trebucket lib remove NAME VERSION --yes [--force]

A shared library is a set of files many games use, a DirectDraw wrapper, a
Glide emulator or a runtime, kept once in the config folder under
libs/NAME/VERSION and taken into a version as a layer:

  "layers": [{"path": "game.zip"}, {"lib": "cnc-ddraw"}]

A layer without "version" takes the newest installed version; one with it
takes that version only. Layer order decides which file wins. A library can
add DLL overrides (the version's own win) and registry files (imported before
the version's own). Layers mode only.

Projectiles install libraries with flib(), which always asks first and
shows every file, override and registry line. Libraries that come with
trebucket are looked up first and cannot be removed.

list shows every installed version and how many game versions take it.
show prints the manifest, overrides, registry text, where it came from and
which versions take it; VERSION defaults to the newest.
remove deletes one version from the config folder. A version some game takes
is kept unless --force.

  --force     remove a library version games still take

--json list: {"libraries": [{"name", "version", "description", "licence",
  "url", "builtin", "dir", "dllOverrides", "registry", "provenance"?,
  "users"}], "warnings"}
--json show: one library as above, plus "otherVersions" and "registryText"
  ({file: [lines]})
--json remove: {"removed", "name", "version", "dir", "users", "dryRun"?}
)"},
        {QStringLiteral("projectile"), R"(trebucket projectile inspect <file>
trebucket projectile apply <file> [--into DIR] [--fetch] [--from DIR]...
    [--accept sha256:HASH]... [--answer "QUESTION=Y"]... [--file "PROMPT=PATH"]...
    [--events]
trebucket projectile hash <file> [<other image>]

A projectile is a zip with a script, projectile.txt, and any files that may be
shared. It builds a game folder inside your folder of games. It holds no
copyrighted game data: you bring your own copy.

Projectiles, like all software, can be careless or hostile. Inspect this one or
get it from someone you trust. trebucket tries to protect you, but can't
guarantee it.

<file> may also be the name of a projectile that comes with trebucket
(share/trebucket/projectiles), such as cnc-ddraw: `trebucket projectile apply
cnc-ddraw --fetch` installs that shared library (see `help lib`).

inspect checks the script and shows it with every URL, hash, question and
bundled file. It reads only and runs nothing.

A projectile may have a bundle beside it: <name>.bundle next to
<name>.projectile, a zip of freely redistributable extras (patches, mods, fan
translations). It is used only when the script pins its sha256 with
bundle("sha256:..."); then fbnd() reads from it and fget() takes what it has
instead of downloading. A script may also pin named bundles,
bundle("gray", "sha256:...") for <name>-gray.bundle, kept apart so they can be
left out or shared separately; only fbnd(path, "gray") reads one, fget() never.
inspect says whether each was found and used.

hash prints the hashes verify() takes for a file: its sha256 and, for a disc
image (.iso, .cue, .mds, .bin, .img, .mdf), its disc-sha256, the hash of the
disc's file system that every good rip of that disc shares, and its
discfs-sha256, the hash of the files on it that other pressings and copies
with the same files share, with "+audio:" and each audio track's audible
length in seconds, then those lengths on their own as a redbook: check that
ignores the data track, followed by the disc's tracks. For a floppy image (.ima,
.imd, or an .img that holds no CD) it prints its floppy-sha256, the hash of
its sectors that an .ima, .img and .imd of the disk share, and its
floppyfs-sha256, the hash of the files on its FAT file system. Given two disc
or floppy images it compares them file by file instead: what only one has
and what differs. It reads only.

apply runs it. An existing folder is refused, unless it holds an unfinished
run of the same projectile; then the run starts from the top and reuses the
files it already got. A script ending in build_config() adds its game to the
library, once you approved what it runs; without one you get just the folder.
While code execution is forbidden, apply is refused (see `help config`).

The language is in docs/projectile-syntax.md.

  --into DIR      the folder of games; else the setting library/gamesDir
  --fetch         allow downloads; without it fget returns false and says why
  --from DIR      where fget(name, "local") looks; repeat for more
  --accept HASH   approve the file, game entry or library (flib) with this
                  exact sha256 (or disc-sha256, floppy-sha256) ahead of time
  --answer Q=Y    answer ask(Q) ahead of time, Y or N
  --file T=PATH   answer fask(T) ahead of time; for fdsc(T) PATH is a disc
                  image, or a CD drive (/dev/sr0) to rip; for fflp(T) a
                  floppy image, or a floppy drive (/dev/fd0); for dask(T) the
                  folder to copy in; also answers the prompt for a missing
                  runner (innoextract, cdrdao)
  --events        JSON lines on stdout, answers as JSON lines on stdin:
                  {"event":"line","text","script"}, {"event":"progress","what",
                  "done","total"}, {"event":"ask","kind","text",...} answered
                  by {"answer":true}, {"event":"file","text"} answered by
                  {"path":"..."} ("" cancels), {"event":"folder","text"} answered
                  the same way, {"event":"disc","text","drives":
                  [{"device","name","note"}],"media"} answered by {"path":
                  "..."} (an image, or a device to rip; media is disc or
                  floppy), {"event":"end","report":{...}}

On a terminal the prompts are asked there. With nobody to ask (no terminal, or
--json) a run stops at the first prompt, says what it needs and exits 6: run
it again with the answer. Nothing takes a prompt for granted, and --yes does
not answer any.

Exit codes: 0 finished, 1 failed or stopped by the script, 2 usage, 5 the
script has errors, 6 needs an answer.

JSON: inspect gives {"name","version","workdir","sha256","gets","hashes",
"questions","filePrompts","runs","libs","discs","floppies","folders","bundled",
"bundles","script"} ("workdir" "" for a script that builds in a scratch
folder; "bundles" is [{"name","pins","path","found","sha256","trusted",
"files","reads","note"}], "name" "" for the main bundle, and a get the main
bundle has carries "inBundle"); hash gives {"file","sha256",
"discSha256","dataFile","discError","discfsSha256","discfsFiles",
"audioLengths","redbook","discfsError","tracks":[{"number","audio","lba","sectors",
"pregap"}],"leadout"}, the disc keys only for a disc image, or {"file",
"sha256","floppySha256","missingSectors","floppyError","floppyfsSha256",
"floppyfsFiles","floppyfsError"} for a floppy image, and for two images
{"a","b","aSha256","bSha256","same","onlyA","onlyB","differ"}; apply gives {"outcome":
"done|failed|stopped|needs_answer","folder","message","softFailures",
"unverified","accepted","need","output"}; need.kind is ask, file, accept,
config, library, runner, disc or floppy.
)"},
        {QStringLiteral("convert"), R"(trebucket convert <game>[:<version>] [--output FILE.zip]

Packs a folder-mode version's folder into a ZIP (default <game folder>/<version>.zip),
verifies it by reading every file back, and switches the version to archive
mode. Launcher files, logs, the cover and screenshot folders, data dirs,
patches and other archives are left out. The folder itself is not changed; delete the game
files by hand once the archive works. Exit 4 while the game runs.

--json: {"game", "version", "sourceFolder", "archive", "excluded": [...],
         "converted": true, "files", "bytes", "sha256", "warnings", "diff"}
)"},
        {QStringLiteral("patch"), R"(trebucket patch make <original> <modified> [--as REL] [--output FILE] [--force]
trebucket patch make <original> <modified> --bps [--output FILE.bps] [--force]

Makes a patch that turns <original> into <modified>, checks it by applying
it in memory, and writes it (an existing file is replaced only with --force).

Without --bps: a git-style patch (default <modified>.patch), from two files
or two folders compared file by file. Text files get unified hunks, binary
files (a NUL byte in the first 8000 bytes) a GIT binary patch, and new,
deleted and executable files are recorded too. For two files, --as sets
the work-dir path written into the patch (default: the name of <modified>).
Use it in a version as {"path": "FILE.patch"} under "patches" (strip 1).

With --bps: a BPS patch of one file (default <modified>.bps). Use it as
{"path": "FILE.bps", "file": "<path in the work dir>"}. Files up to 512 MiB
are searched for moved and repeated data (about 4 bytes of memory per byte
of the two files). Bigger ones, and two files of the same size over 64 MiB
(a disc image patched in place, such as a translation), are compared at
the same offsets instead, streaming, at any size: data moved or inserted
there makes a big patch. The files are mapped, not read into memory, and
applying a patch streams the same way.

trebucket applies both kinds itself, with no outside tool. Text patches are
unified diffs (diff -u, git diff) and git binary diffs (git diff --binary);
every context line must match, though a hunk may sit at an offset, and
paths match regardless of case. Binary and .bps patches are applied only
to the exact file they were made from (checked by hash or CRC32) and the
result is checked too. A patch applies all or nothing.

trebucket also applies RTPatch patches (Pocket Soft), as shipped by many
old game updates, but cannot make them: list a .rtp file, or the update's
self-applying .exe, as {"path": "update.exe"} with no "file". The .exe is
read, never run. The patch names its own files and knows each version of
them by size and checksum; a file it can patch is patched, one already
patched is left alone, a missing one is skipped, anything else fails.
Variant folders such as 1\GAME.exe land on the file in the work dir root.
{"path": "update.exe", "skip": ["GAME.exe"]} leaves the files listed alone
whatever they hold, e.g. an exe a re-release changed, and applies the
rest. Only patches that modify existing files are supported.

--dry-run makes and checks the patch but writes nothing.

--json (text): {"original", "modified", "output", "format": "git", "strip": 1,
                "files", "patchSize", "written"}
--json (--bps): {"original", "modified", "output", "originalSize", "modifiedSize",
                 "originalCrc32", "modifiedCrc32", "patchSize",
                 "method": "search"|"linear", "written"}
)"},
        {QStringLiteral("sync"), R"(trebucket sync [--light]
trebucket sync status
trebucket sync resolve <n|all> --use-local | --keep

With the config folder set by `trebucket config dir` (a share, a NAS),
trebucket keeps a copy of it in ~/.config/trebucket/local_copy: the
settings, the library, the profiles and, for each game, its trebucket.json,
play time and cover, and the saves (data dirs) of the versions whose build
is kept on this machine (keepBuild). If the config folder or a game folder
cannot be reached, trebucket reads the copy instead: the library still
lists every game, and kept builds still launch, saving to the copy.

sync brings both sides together, file by file. A file changed on one side
only is copied over; changed on both, play time, deleted.txt and the
library are merged, and for anything else the shared version is kept and
yours is saved next to it as a conflict copy (FILE.conflict-HOST-TIME, or
conflicts/HOST-TIME/ in a data dir) for you to pick. Logs and screenshots
made offline are moved over.

Every command syncs the config and the games' trebucket.json and play time
first (--light does only that); launching a game syncs its saves before and
after the session. A running game's saves are skipped by `sync`.

status: whether the config folder and each game folder can be reached, and
the conflicts, numbered. resolve: --use-local puts your version in place of
the shared one, --keep deletes your copy.

Offline, nothing stops another machine from playing the same game with the
same profile; the two sets of saves meet as conflicts on the next sync.

--json (sync): {"enabled", "configOnline", "offlineGames", "pulled", "pushed",
                "merged", "removed", "conflicts": [{"file", "copy", "game"?,
                "when"}], "skipped", "errors"}
--json (status): {"dir", "target", "configOnline", "offlineGames",
                  "conflicts": [{"index", "file", "copy", "game"?, "when"}]}
--json (resolve): {"useLocal", "resolved": [...]}
)"},
        {QStringLiteral("remote"), R"(trebucket remote [status]
trebucket remote url URL | --clear
trebucket remote set keep-sources|sync-saves on|off | set dir PATH
trebucket remote login [NAME] [--key]
trebucket remote logout
trebucket remote list
trebucket remote add ID
trebucket remote remove GAME [--delete --yes]
trebucket remote update GAME[:VERSION] [--check]
trebucket remote sync

Plays games from another machine's `trebucket serve` (its HTTP API, see
`trebucket help serve`): self-hosted Steam at home. The server URL is set
once per machine; each local profile signs in to a profile on the server
(NAME, by default the local profile's id; without profiles, one sign-in for
the machine). The password, or with --key the server's key, is read from
stdin. The sign-in is kept in ~/.config/trebucket/remote.json (0600), never
in a shared config folder; the server can revoke it by changing the
profile's password. Changing the URL drops every sign-in.

add makes a mirror folder for a server game (in $XDG_DATA_HOME/trebucket/
remote/<host>/<id> or the folder `set dir` names) with its trebucket.json and
cover; it is listed with the library's games on this machine only. Its files
are downloaded the first time a version is launched (or with `update`):
- archive mode: the archives, folder layers, patches and registry files the
  version builds from; the build is always kept (keepBuild). The saves (the
  data dirs) are synced with the profile's on the server before and after
  each session, file by file: a change on one side goes to the other; a file
  changed on both takes the server's, this machine's is put in
  .trebucket-remote/conflicts/. sync-saves off keeps the saves here.
  keep-sources off deletes the downloaded sources once the build is made.
- folder mode: a plain copy of the folder, played in place; saves are not
  synced, and an update may overwrite them.
Play time goes to the profile's stats on the server. What cannot be sent
(the server unreachable, the game running there) is queued and goes with
the next session, `remote sync`, or the window/serve's periodic sync.
`remote sync` exits 1 while anything is still queued.

remove forgets a remote game, leaving its folder; --delete --yes also
deletes the folder (downloads, the saves kept here, anything still queued)
and its kept builds.

`launch` plays what is here and says when the server has an update
("An update is available"); `launch --update` fetches it first (the build is
remade), as does `remote update`. --check only compares.

Only the server's admins (or the key) change its library or settings over
the network. The server is meant for the LAN, and its HTTP is plain: see
`trebucket help serve`.

--json (status): {"url", "dir", "keepSources", "syncSaves", "signIns": {...},
                  "games": [{"id", "folder"}], "profile", "signedIn", "pending"}
--json (list): the server's `list --json` entries, each with "added" (the
               mirror folder here, or null)
--json (update): {"game", "version", "checked", "downloaded",
                  "updateAvailable", "docChanged", "files", "bytes", "removed"}
--json (sync): {"errors": [...], "pending"}
)"},
        {QStringLiteral("help"), R"(trebucket help [command]

Prints help for all commands or one command.
)"},
        {QStringLiteral("import-dbgl"), R"(trebucket import-dbgl [--dry-run]

Import from DBGL. Not implemented yet.
)"},
    };
    return t;
}

} // namespace

bool isCommand(const QString &name) { return texts().contains(name); }

QString helpText(const QString &command)
{
    if (command.isEmpty())
        return QString::fromUtf8(kOverview);
    return QString::fromUtf8(texts().value(command, kOverview));
}

} // namespace tb::cli
