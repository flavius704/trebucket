# trebucket.json reference

Generated from `trebucket schema` (JSON Schema 2020-12, `$id` trebucket.json/1); regenerate with `python3 -I docs/gen-schema-md.py` after changing src/core/schema.cpp. `trebucket validate` checks a file against it and against the files on disk.

Sections: [top level](#trebucketjson-top-level) · [version](#version) · [version.dataRules[]](#versiondatarules) · [disc](#disc) · [version.external[]](#versionexternal) · [version.patches[]](#versionpatches) · [version.processes](#versionprocesses) · [version.saveStates](#versionsavestates) · [version.saveStates.select](#versionsavestatesselect) · [source](#source) · [layer](#layer) · [wine](#wine) · [wine.drives.<name>](#winedrivesname) · [gamepad](#gamepad) · [padAction](#padaction) · [padLayer](#padlayer) · [padStick](#padstick) · [links[]](#links)

## trebucket.json (top level)

Metadata and versions of one game. Lives in the game folder. Paths are relative to the game folder unless absolute. Placeholders {gamedir} {root} {data} {version} {profile} and the disc ones ({disc}, {discN}, {discs}, {disc_x}, {discs_x}; see discs) are expanded in arguments, workingDir, env values, pre/post commands, wine.drives paths and external targets.

| Key | Type | Description |
|---|---|---|
| `id` **required** | string | Short slug, unique in the library; used in CLI references. (pattern `^[a-z0-9][a-z0-9._-]*$`) |
| `schema` **required** | integer | Format version of this file. Older files are upgraded as they are read (`trebucket migrate` rewrites them); a newer one than this build knows is refused. (≥ 1) |
| `title` **required** | string | Name shown in the library. (not empty) |
| `versions` **required** | array of [version](#version) | Ways to run the game, e.g. languages, patched and vanilla, a source port. (at least 1 item) |
| `coverDir` | string | Folder of cover images, absolute or relative to the game folder. Default Cover. |
| `custom` | map of name → string or number or boolean | User-defined fields shown as extra columns. |
| `defaultVersion` | string | Id of the version started by double-click/Enter. Defaults to the first version. |
| `developer` | string | Free text. |
| `favourite` | boolean | Starred in the library; the Favourites filter shows these. |
| `gamepad` | [gamepad](#gamepad) | Maps a gamepad to keyboard and mouse while the game runs (any runner; needs /dev/uinput). Having it, even as {}, turns mapping on: the runner's default from the config folder's gamepad.json, then the gamepad of the shared libraries the version takes (lib.json; one there turns mapping on too), then this, then the version's gamepad, each changing just the buttons, stick fields and layers it names. false: off. `trebucket pad show <game>` prints what a version ends up with. |
| `genre` | string | Free text. |
| `isMultiplayer` | boolean or string | false (the default): every pad acts the same and pad assignments are ignored. hotSeat: players take turns on the same buttons, played like false. split: each player has their own input; launching asks who plays. (one of `false`, `"hotSeat"`, `"split"`) |
| `links` | array of [object](#links) | Manuals, maps, web pages: shown in the details pane and opened with the desktop's default application. |
| `maxPlayers` | integer | How many can play at once. Required with isMultiplayer split. (≥ 1) |
| `network` | boolean | false: the game starts cut off the network, the internet and the LAN alike (only loopback), whatever the settings say. true: it reaches the network even when the settings block games (network/blockGames), as long as they let games lift that (network/allowGameOverride); otherwise it changes nothing. Absent: as the settings say. `launch --network=on\|off` goes over it for one launch. |
| `notes` | string | Shown in the details pane. |
| `notesFormat` | string | How notes are rendered. Default markdown. (one of `"markdown"`, `"plain"`) |
| `platform` | string | Free text shown in the platform column, e.g. DOS, Windows, Linux. |
| `publisher` | string | Free text. |
| `screenshotsDir` | string | Folder of screenshots, absolute or relative to the game folder (e.g. where the game saves them). Default Screenshots. With profiles: {profile} in the path is replaced by its id; else a folder inside a data dir is that profile's copy of it, and any other gets /<id> added. |
| `status` | string | Free text, e.g. playing, finished, broken. |
| `year` | integer or null | Release year. (1950–2200) |
| `^player[1-9][0-9]*Mapping$` (pattern) | [gamepad](#gamepad) | What player N's pads do in a split game, over the gamepad mapping: a mapping (each player its own keys, on one keyboard the game sees) or {"virtualPad": true} (that player gets a pad of their own). false: player N is not mapped. |

No other keys are allowed.

## version

One way to run the game: a runner, an executable and where the files come from.

| Key | Type | Description |
|---|---|---|
| `executable` **required** | string | Program to run. A name without '/' is looked up in the runners (Settings, `trebucket config runner`), then on PATH; a relative path is relative to workingDir. For runner wine: the Windows .exe. |
| `id` **required** | string | Unique in the game; used as <game>:<id> in the CLI and in data/<id>. (pattern `^[A-Za-z0-9][A-Za-z0-9._-]*$`) |
| `arguments` | array of string | Passed as is, never through a shell; placeholders are expanded. |
| `checkpointWatch` | array of string | Archive mode: the folders live checkpoints watch, relative to the work dir, e.g. Saves or Data/Save* (* ? [..] per name, ** any depth). For games with very many folders, which would use up the inotify watches (fs.inotify.max_user_watches). Changes elsewhere are still saved when the game exits. Default: the whole work dir. |
| `checkpoints` | boolean | Archive mode: save changes while the game runs. Default true. |
| `data` | string | Archive mode: default data dir. Default data/<version id>. With profiles each has its own: {profile} in the path is replaced by its id, else /<id> is added. |
| `dataRules` | array of [object](#versiondatarules) | Archive mode: first rule whose glob matches a changed path decides its data dir. Globs are case-insensitive. |
| `discs` | array of [disc](#disc) | CDs and DVDs in drives, in order. Wine: the drive is a CD-ROM holding the files of the inserted disc's data track (taken out of the image into the disc cache once), with the disc's label and serial number. Other runners get the images through placeholders: {disc} (the inserted disc of the first drive), {disc1}…{disc99} (by place in this list), {discs} (every image of the first drive in double quotes, the inserted one first, for a command line such as "imgmount d {discs} -t cdrom"), and {disc_e}/{discs_e} for drive e. The cache is never saved with the game: archive mode keeps it beside the build in the work root (<game>@<version>.discs), folder mode in disc-cache/<version> of the game folder. |
| `env` | map of name → string | Variables set on top of the launcher's environment; placeholders are expanded. |
| `exclude` | array of string | Archive mode: globs of paths that are never saved. |
| `external` | array of [object](#versionexternal) | Archive mode: paths in the work dir that are symlinks to files outside it (e.g. a big music folder kept unpacked). |
| `gamepad` | [gamepad](#gamepad) | This version's gamepad mapping, over the game's (see the top-level gamepad). false: this version is not mapped even when the game is. |
| `home` | string | Archive mode: keep the files a game writes to its home folder with the game's own (saved to the data dir, per profile, restored in the next build). xdg: XDG_CONFIG_HOME, XDG_DATA_HOME and XDG_STATE_HOME point into .trebucket-home/ in the work dir (.config, .local/share, .local/state); HOME stays. full: HOME is .trebucket-home/ too (XDG_CACHE_HOME stays the real cache, XAUTHORITY the real one). Default off. (one of `"off"`, `"xdg"`, `"full"`) |
| `homeLinks` | array of string | With home xdg or full: paths relative to the real HOME linked into .trebucket-home/ (and never saved), e.g. .asoundrc or .config/pulse. |
| `isMultiplayer` | boolean or string | This version's, over the game's. (one of `false`, `"hotSeat"`, `"split"`) |
| `keepBuild` | boolean | Archive mode: keep the work dir between launches (in the work root, as <game>@<version>) and rebuild it only when a layer or patch changes, is added or is removed, or the build settings change. Saves still go to the data dirs; changes made there by another machine are copied in before the game starts. Default false; new versions get true. |
| `keepDataTrackCache` | boolean | Keep the disc cache between launches. Default true; false deletes it when the game exits. Removing the kept build deletes it either way. |
| `label` | string | Name shown instead of the id. |
| `maxPlayers` | integer | This version's, over the game's. (≥ 1) |
| `network` | boolean | This version's, over the game's (see the top-level network). |
| `patches` | array of string or [object](#versionpatches) | Archive mode: patch files (relative to the game folder) applied in order after the work dir is built. Files ending in .bps are BPS patches, applied by trebucket and checked by CRC32 before and after. Files ending in .rtp or .exe are RTPatch patches (a self-applying .exe is read, never run): each file the patch names is matched by size and checksum against every version the patch knows, patched if it is a known source, left alone if already patched or listed in skip and skipped if missing; any other version fails the patch; a record path whose folder is not in the work dir lands on the file of that name at the top (variant folders such as 1\GAME.exe). Only MODIFY records with one source are supported. Anything else is a unified diff or git diff (binary hunks included), applied by trebucket with every context line matching and paths matched regardless of case. Each patch applies all or nothing. (not empty) |
| `pause` | string | focus: the emulator pauses itself when it loses the focus, so pauseKeys is not typed. Default keys. (one of `"keys"`, `"focus"`) |
| `pauseKeys` | array of string | Keys that pause and resume the game (a toggle): typed when the PS menu opens over it and again when the menu goes back to it. Empty: no pausing. A shared library can give them. |
| `post` | array of command (array of strings) | Commands run after the game has ended (before archive-mode changes are saved). |
| `pre` | array of command (array of strings) | Commands run before the game, in the same environment. |
| `processes` | [object](#versionprocesses) | Processes the session waits for besides the launched ones and what they start. Patterns are globs matched against a process's executable path, its argv[0] (Windows paths with \ read as /) and its name, ignoring case, e.g. Game.exe or */bin/game. |
| `runner` | string | Default native. wine: runs Wine with executable as the Windows program and manages a prefix. dosbox-x and custom run like native and only label the version. (one of `"native"`, `"wine"`, `"dosbox-x"`, `"custom"`) |
| `saveStates` | [object](#versionsavestates) or boolean | Save game state and Load game state in the kiosk's PS menu, done by typing the emulator's keys (as processes.quitKeys). A shared library the version takes can give these (lib.json); what the version says goes over it, field by field, and false turns them off. Needs write access to /dev/uinput. |
| `source` | [source](#source) | Default: the game folder itself (folder mode). |
| `verifyBeforeLaunch` | boolean | Archive mode: check every layer's sha256 before building the work dir. Default false. |
| `wine` | [wine](#wine) | Only for runner wine. |
| `workRoot` | string | Archive mode: where work dirs are created. Default from launcher settings. |
| `workingDir` | string | Default {root}. |
| `^player[1-9][0-9]*Mapping$` (pattern) | [gamepad](#gamepad) | This version's mapping for player N, over the game's. |

No other keys are allowed.

## version.dataRules[]

| Key | Type | Description |
|---|---|---|
| `dir` **required** | string | Data dir for matching paths, relative to the game folder; versions may share one (e.g. data/saves). Per profile as for data. |
| `paths` **required** | array of string | Globs on paths in the work dir. (at least 1 item) |

No other keys are allowed.

## disc

| Key | Type | Description |
|---|---|---|
| `image` **required** | string | An .iso, a .cue (with the files it names beside it), an .mds (with its .mdf), or a bare .bin/.img/.mdf: relative to the game folder, or a path inside archive. (not empty) |
| `archive` | string | A .zip or .7z in the game folder that holds the image (and the files a .cue or .mds names, in the same folder of the archive). Taken out into the disc cache. (not empty) |
| `drive` | string | Drive letter, not c. Default d. Wine: must not also be in wine.drives. (pattern `^[a-yA-Y]$`) |
| `encoding` | string | Charset of ZIP names without the UTF-8 flag. Default CP437. |
| `inserted` | boolean | In the drive at launch; at most one per drive. Default: the drive's first disc. |
| `label` | string | What the disc is called where it is changed (window, kiosk, trebucket disc), such as "Play disc". Default: the image's file name without its extension. (not empty) |

No other keys are allowed.

## version.external[]

| Key | Type | Description |
|---|---|---|
| `path` **required** | string | Path inside the work dir that is not extracted. |
| `target` **required** | string | File or folder it is symlinked to. |

No other keys are allowed.

## version.patches[]

A path, or {path, strip} for a text patch, or {path, file} for a .bps patch. An RTPatch patch is a path, or {path, skip}.

| Key | Type | Description |
|---|---|---|
| `path` **required** | string | (not empty) |
| `file` | string | BPS patches (required): the work-dir file the patch changes, matched regardless of case. A patch made from an empty file creates it. (not empty) |
| `skip` | array of string | RTPatch patches: work-dir files the patch leaves alone whatever they hold (matched regardless of case, / or \), e.g. an exe a re-release changed, so the rest still applies. (not empty) |
| `strip` | integer | Text patches: leading path components dropped from the patch's paths (like patch -p). Default 1. (≥ 0) |

No other keys are allowed.

## version.processes

Processes the session waits for besides the launched ones and what they start. Patterns are globs matched against a process's executable path, its argv[0] (Windows paths with \ read as /) and its name, ignoring case, e.g. Game.exe or */bin/game.

| Key | Type | Description |
|---|---|---|
| `ignore` | array of string | Processes started by the game that do not keep the session open (crash handlers, helpers left behind); when only they are left they are stopped (SIGTERM). |
| `quitKeys` | array of string | Keys typed, in order, when the session is asked to stop (trebucket stop, Stop in the GUI or kiosk), before the game is sent SIGTERM: for programs that ignore SIGTERM or lose what they save on quitting, e.g. ["esc"] for MAME. Each is a key or a combination such as ctrl+f9 (`trebucket pad keys` lists the names). They go to the window that has the focus; the kiosk steps aside for the game first. Needs write access to /dev/uinput, as the gamepad mapping does. |
| `quitSeconds` | integer | How long the game has to quit after quitKeys before it is sent SIGTERM. Default 10. (≥ 1) |
| `waitFor` | array of string | For launchers that hand the game over to a program already running (a store client, a service) and exit: when the launched processes are gone, the session waits for processes matching these, of the same user and started since the launch. |
| `waitForSeconds` | integer | How long to look for a waitFor process after the launched ones exit. Default 30. (≥ 0) |

No other keys are allowed.

## version.saveStates

Save game state and Load game state in the kiosk's PS menu, done by typing the emulator's keys (as processes.quitKeys). A shared library the version takes can give these (lib.json); what the version says goes over it, field by field, and false turns them off. Needs write access to /dev/uinput.

| Key | Type | Description |
|---|---|---|
| `files` | string | The state files: a glob relative to the game's tree (the work dir in archive mode) with {n} or {i} for the slot, {n:02} zero-padded, e.g. .trebucket-home/.config/PCSX2/sstates/*.{n:02}.p2s. The menu shows when each slot was saved, and a save is confirmed when its file changes. |
| `load` | array of string or array of any | Keys typed to load, as save. |
| `save` | array of string or array of any | Keys typed to save, in order, with {n} for the slot (1..slots) and {i} for the slot from 0, e.g. ["shift+f{n}"] or ["{i}", "f5"]; or one list of keys per slot. With select: the keys that save to the current slot. |
| `select` | [object](#versionsavestatesselect) | For emulators that only have next/previous slot keys: trebucket counts the current slot from start and moves it with these before save/load. |
| `slots` | integer | How many slots the menu offers. (1–99) |
| `thumbnail` | string | A picture of the moment: zip:NAME for an entry in the state file (a zip), sidecar:.EXT for a file beside it with that extension. |
| `whilePaused` | boolean | The emulator saves and loads while paused. Default false: pauseKeys is typed first to resume it. |

No other keys are allowed.

## version.saveStates.select

For emulators that only have next/previous slot keys: trebucket counts the current slot from start and moves it with these before save/load.

| Key | Type | Description |
|---|---|---|
| `next` | string |  |
| `previous` | string |  |
| `start` | integer | The emulator's slot when it starts. Default 1. (≥ 1) |

No other keys are allowed.

## source

Where the game files come from. `type` picks the mode: `folder` runs in place; `archive` and `layers` build a throwaway work dir and keep changes in the data dirs.

| Key | Type | Description |
|---|---|---|
| `type` **required** | string | layers: the work dir is built from source.layers, applied in order. (one of `"folder"`, `"archive"`, `"layers"`) |
| `contentHash` | string | Hash of the files the archive holds, for verify: survives a repack (verify --store writes it). (64 hex digits) |
| `encoding` | string | Charset of ZIP names without the UTF-8 flag. Default CP437. Not used for 7z (names are Unicode). |
| `extractor` | array of string | Archive: an outside program that unpacks the file instead of trebucket (for formats it does not read), without a shell: {in} is the file, {out} an empty folder it fills, {gamedir} the game folder. What it puts in {out} is laid over the work dir like a folder layer. Default: the one set for the file extension with trebucket config extractor, if any. verify checks only the sha256 of such a layer. (at least 1 item) |
| `layers` | array of [layer](#layer) | type layers: archives and folders applied in order. Files replace files and folders merge; above the first layer a path matches an existing one regardless of case, keeping the existing spelling. (at least 1 item) |
| `maxFiles` | integer | Extraction limit in entries. Default 1000000. (≥ 1) |
| `maxSize` | integer | Extraction limit in bytes. Default 64 GiB. (≥ 1) |
| `path` | string | Folder or archive (.zip or .7z), relative to the game folder. Default '.' for folders. |
| `readOnly` | boolean | chmod a-w the archive before launch. |
| `sha256` | string | Archive checksum for verify. (64 hex digits) |

No other keys are allowed.

## layer

One entry of `source.layers`: an archive or a folder laid over the ones before it.

| Key | Type | Description |
|---|---|---|
| `contentHash` | string | Hash of the files the layer contributes (after strip/include/exclude), for verify: survives a repack, and works for folder layers too. (64 hex digits) |
| `encoding` | string | Charset of ZIP names without the UTF-8 flag. Default CP437. |
| `exclude` | array of string | Globs on the stripped path of entries left out. |
| `extractor` | array of string | Archive: an outside program that unpacks the file instead of trebucket (for formats it does not read), without a shell: {in} is the file, {out} an empty folder it fills, {gamedir} the game folder. What it puts in {out} is laid over the work dir like a folder layer. Default: the one set for the file extension with trebucket config extractor, if any. verify checks only the sha256 of such a layer. (at least 1 item) |
| `include` | array of string | Globs on the stripped path; only matching entries are used. Case-insensitive; a pattern without / matches the name at any depth. |
| `into` | string | Subfolder of the work dir the layer goes into. |
| `lib` | string | A shared library (trebucket lib list) instead of a path: its files are the layer, its DLL overrides and registry files go to the version. Layers mode only. (pattern `^[a-z0-9][a-z0-9._+-]{0,63}$`) |
| `path` | string | Relative to the game folder. Required unless lib is given. |
| `sha256` | string | Archive checksum for verify. (64 hex digits) |
| `strip` | integer | Leading path components dropped (an archive with a top folder: 1). (≥ 0) |
| `track` | array of string | Folder layers of a kept build (keepBuild): globs on the stripped path of the files whose change means a rebuild. Default: every file the layer contributes. For a folder the game also writes into (logs, saves), name just the files that matter, e.g. the executable. |
| `type` | string | Default: archive for .zip/.7z paths, with an extractor, or with an extension that has one set (trebucket config extractor); folder otherwise. (one of `"archive"`, `"folder"`) |
| `version` | string | With lib: the library version. Default: the newest installed. (pattern `^[0-9A-Za-z][0-9A-Za-z._+-]{0,63}$`) |

No other keys are allowed.

## wine

Wine settings of a `runner: "wine"` version.

| Key | Type | Description |
|---|---|---|
| `arch` | string | WINEARCH of a new prefix. Default win64. (one of `"win64"`, `"win32"`) |
| `binary` | string | A runner name (Settings, `trebucket config runner`), a wine executable or a wine/Proton build folder. Default: the runner wine, else wine on PATH. |
| `debug` | string | WINEDEBUG; default fixme-all. |
| `dllOverrides` | array of string | e.g. ddraw=n,b |
| `drives` | map of name → [object](#winedrivesname) | Drive letter (a-y, not c) -> mapping. Re-applied on every launch. |
| `prefix` | string | game (default), version, or a path to an existing prefix. |
| `registry` | array of string | .reg files in the game folder; imported on creation and when changed. |
| `registryCapture` | string | Save what the game changes in the registry (HKCU and HKLM) as registry.reg in the version's data dir (per profile; folder mode: wine-saves/registry.reg) and import it before the next launch; what an earlier capture imported is put back first, so profiles and versions sharing a prefix each see their own. all: every key except the ones Wine itself keeps changing (devices, fonts, drives, Software\Wine) - for finding out what a game uses; the session log lists the keys. listed: only registryKeys. Default off. Needs waitWineserver. (one of `"off"`, `"all"`, `"listed"`) |
| `registryIgnore` | array of string | Keys never captured, with everything below them. |
| `registryKeys` | array of string | For registryCapture listed: keys captured with everything below them, e.g. HKCU\Software\Studio\Game or HKLM\Software\Studio (also matches Software\Wow6432Node\Studio). |
| `saveDirs` | array of string | Paths relative to the Wine user profile (drive_c/users/<user>, or drive_c/users/steamuser with a Proton build), e.g. AppData/Roaming/Studio, linked out of the prefix. |
| `waitWineserver` | boolean | Also wait for wineserver -w before the game counts as ended. Default true. |

No other keys are allowed.

## wine.drives.<name>

| Key | Type | Description |
|---|---|---|
| `path` **required** | string | Folder the letter points at (a symlink in the prefix's dosdevices); placeholders are expanded. |
| `type` | string | Drive type Windows reports, set in the prefix's registry. Default: left to Wine. (one of `"hd"`, `"cdrom"`, `"floppy"`, `"network"`) |

No other keys are allowed.

## gamepad

| Key | Type | Description |
|---|---|---|
| `buttons` | map of name → [padAction](#padaction) | Button name to action. Buttons are positional: south (cross / A), east, west, north, l1, r1, l2, r2 (triggers, pressed past half way), l3, r3 (stick clicks), select, start, touchpad, up, down, left, right (d-pad). The PS / Guide button is the kiosk's and cannot be mapped. |
| `dpad` | string | The four d-pad buttons at once; single buttons in buttons still win. (one of `"arrows"`, `"wasd"`, `"none"`) |
| `layers` | map of name → [padLayer](#padlayer) | Named mappings put on top while a button with {"layer": name} is held: what a layer names wins, the rest is the base mapping's. |
| `leftStick` | [padStick](#padstick) |  |
| `passthrough` | boolean | The game sees the real pad too. Default false: trebucket takes the pad's input devices for itself and hides it from SDL and Wine in the game, so a game that reads pads does not act twice. |
| `rightStick` | [padStick](#padstick) |  |
| `virtualPad` | boolean | Instead of keys, the game gets a virtual gamepad that the real pads feed; it stays when a real pad is swapped. The rest of the mapping is not used. |

No other keys are allowed.

## padAction

A key or combination ("ctrl+s", "f5", "space"), a mouse button (mouse_left, mouse_right, mouse_middle, mouse_back, mouse_forward), a wheel step (wheel_up, wheel_down, wheel_left, wheel_right) or none; `trebucket pad keys` lists the names. Keys are positions on a US keyboard, the layout in use decides the character. Or an object.

| Key | Type | Description |
|---|---|---|
| `disc` | string or integer | Instead of a key: changes the disc of a running game, as `trebucket disc` does: next, previous, eject or a disc number (as in {discN}). Wine only; DOSBox-X changes discs with its own Ctrl+F4. |
| `drive` | string | With disc: the drive, when the version has several. Default: the drive of disc N, else the first. (pattern `^[A-Za-z]:?$`) |
| `key` | string | The key, combination, mouse button or wheel step. |
| `layer` | string | Instead of a key: while held, this layer (of layers) is on top. (not empty) |
| `toggle` | boolean | A press holds the key down until the next press. |
| `turbo` | number | Pressed this many times per second while the button is held. (0–30) |

No other keys are allowed.

## padLayer

| Key | Type | Description |
|---|---|---|
| `buttons` | map of name → [padAction](#padaction) | As in the base mapping; layer buttons cannot be nested. |
| `dpad` | string | (one of `"arrows"`, `"wasd"`, `"none"`) |
| `leftStick` | [padStick](#padstick) |  |
| `rightStick` | [padStick](#padstick) |  |

No other keys are allowed.

## padStick

mouse (moves the pointer), wheel (scrolls), arrows, wasd, none, or an object.

| Key | Type | Description |
|---|---|---|
| `deadzone` | number | Part of the range around the middle that is ignored. Default 0.15. (0–0.9) |
| `down` | [padAction](#padaction) |  |
| `left` | [padAction](#padaction) |  |
| `mode` | string | Default keys when a direction is given, else none. (one of `"mouse"`, `"wheel"`, `"keys"`, `"none"`) |
| `right` | [padAction](#padaction) |  |
| `speed` | number | mouse: pixels per second at full tilt (default 1200); wheel: steps per second (default 10). (0–20000) |
| `threshold` | number | keys: how far the stick is pushed to press a direction's key. Default 0.5. (0.1–0.95) |
| `up` | [padAction](#padaction) |  |

No other keys are allowed.

## links[]

| Key | Type | Description |
|---|---|---|
| `url` **required** | string | URL, or a file path: relative to the game folder, or with archive the path inside it. (not empty) |
| `archive` | string | A .zip or .7z (relative to the game folder) that holds the file; it is extracted to the cache on first open. Without it the file is expected unpacked. |
| `encoding` | string | Charset of ZIP names without the UTF-8 flag. Default CP437. |
| `title` | string | Text shown; default the URL. |

No other keys are allowed.

## command

argv of a command; never run through a shell. The first item is the program: a runner name, a name on PATH, or a path (relative to the working dir).
