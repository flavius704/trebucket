// SPDX-License-Identifier: EUPL-1.2
#include "schema.h"

#include <QJsonDocument>
#include <QRegularExpression>

#include <utility>

namespace tb {

static const char *kSchemaText = R"json({
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "$id": "trebucket.json/1",
  "title": "trebucket.json",
  "description": "Metadata and versions of one game. Lives in the game folder. Paths are relative to the game folder unless absolute. Placeholders {gamedir} {root} {data} {version} {profile} and the disc ones ({disc}, {discN}, {discs}, {disc_x}, {discs_x}; see discs) are expanded in arguments, workingDir, env values, pre/post commands, wine.drives paths and external targets.",
  "type": "object",
  "required": ["schema", "id", "title", "versions"],
  "additionalProperties": false,
  "patternProperties": {
    "^player[1-9][0-9]*Mapping$": { "$ref": "#/$defs/gamepad", "description": "What player N's pads do in a split game, over the gamepad mapping: a mapping (each player its own keys, on one keyboard the game sees) or {\"virtualPad\": true} (that player gets a pad of their own). false: player N is not mapped." }
  },
  "properties": {
    "schema": { "type": "integer", "minimum": 1, "description": "Format version of this file. Older files are upgraded as they are read (`trebucket migrate` rewrites them); a newer one than this build knows is refused." },
    "id": { "type": "string", "pattern": "^[a-z0-9][a-z0-9._-]*$", "description": "Short slug, unique in the library; used in CLI references." },
    "title": { "type": "string", "minLength": 1, "description": "Name shown in the library." },
    "developer": { "type": "string", "description": "Free text." },
    "publisher": { "type": "string", "description": "Free text." },
    "year": { "type": ["integer", "null"], "minimum": 1950, "maximum": 2200, "description": "Release year." },
    "genre": { "type": "string", "description": "Free text." },
    "platform": { "type": "string", "description": "Free text shown in the platform column, e.g. DOS, Windows, Linux." },
    "status": { "type": "string", "description": "Free text, e.g. playing, finished, broken." },
    "favourite": { "type": "boolean", "description": "Starred in the library; the Favourites filter shows these." },
    "notes": { "type": "string", "description": "Shown in the details pane." },
    "notesFormat": { "type": "string", "enum": ["markdown", "plain"], "description": "How notes are rendered. Default markdown." },
    "links": {
      "type": "array",
      "description": "Manuals, maps, web pages: shown in the details pane and opened with the desktop's default application.",
      "items": {
        "type": "object",
        "required": ["url"],
        "additionalProperties": false,
        "properties": {
          "title": { "type": "string", "description": "Text shown; default the URL." },
          "url": { "type": "string", "minLength": 1, "description": "URL, or a file path: relative to the game folder, or with archive the path inside it." },
          "archive": { "type": "string", "description": "A .zip or .7z (relative to the game folder) that holds the file; it is extracted to the cache on first open. Without it the file is expected unpacked." },
          "encoding": { "type": "string", "description": "Charset of ZIP names without the UTF-8 flag. Default CP437." }
        }
      }
    },
    "coverDir": { "type": "string", "description": "Folder of cover images, absolute or relative to the game folder. Default Cover." },
    "screenshotsDir": { "type": "string", "description": "Folder of screenshots, absolute or relative to the game folder (e.g. where the game saves them). Default Screenshots. With profiles: {profile} in the path is replaced by its id; else a folder inside a data dir is that profile's copy of it, and any other gets /<id> added." },
    "custom": {
      "type": "object",
      "description": "User-defined fields shown as extra columns.",
      "additionalProperties": { "type": ["string", "number", "boolean"] }
    },
    "isMultiplayer": { "type": ["boolean", "string"], "enum": [false, "hotSeat", "split"], "description": "false (the default): every pad acts the same and pad assignments are ignored. hotSeat: players take turns on the same buttons, played like false. split: each player has their own input; launching asks who plays." },
    "maxPlayers": { "type": "integer", "minimum": 1, "description": "How many can play at once. Required with isMultiplayer split." },
    "network": { "type": "boolean", "description": "false: the game starts cut off the network, the internet and the LAN alike (only loopback), whatever the settings say. true: it reaches the network even when the settings block games (network/blockGames), as long as they let games lift that (network/allowGameOverride); otherwise it changes nothing. Absent: as the settings say. `launch --network=on|off` goes over it for one launch." },
    "gamepad": { "$ref": "#/$defs/gamepad", "description": "Maps a gamepad to keyboard and mouse while the game runs (any runner; needs /dev/uinput). Having it, even as {}, turns mapping on: the runner's default from the config folder's gamepad.json, then the gamepad of the shared libraries the version takes (lib.json; one there turns mapping on too), then this, then the version's gamepad, each changing just the buttons, stick fields and layers it names. false: off. `trebucket pad show <game>` prints what a version ends up with." },
    "defaultVersion": { "type": "string", "description": "Id of the version started by double-click/Enter. Defaults to the first version." },
    "versions": { "type": "array", "minItems": 1, "items": { "$ref": "#/$defs/version" }, "description": "Ways to run the game, e.g. languages, patched and vanilla, a source port." }
  },
  "$defs": {
    "gamepad": {
      "type": ["object", "boolean"],
      "additionalProperties": false,
      "properties": {
        "buttons": { "type": "object", "additionalProperties": { "$ref": "#/$defs/padAction" }, "description": "Button name to action. Buttons are positional: south (cross / A), east, west, north, l1, r1, l2, r2 (triggers, pressed past half way), l3, r3 (stick clicks), select, start, touchpad, up, down, left, right (d-pad). The PS / Guide button is the kiosk's and cannot be mapped." },
        "dpad": { "type": "string", "enum": ["arrows", "wasd", "none"], "description": "The four d-pad buttons at once; single buttons in buttons still win." },
        "leftStick": { "$ref": "#/$defs/padStick" },
        "rightStick": { "$ref": "#/$defs/padStick" },
        "layers": { "type": "object", "additionalProperties": { "$ref": "#/$defs/padLayer" }, "description": "Named mappings put on top while a button with {\"layer\": name} is held: what a layer names wins, the rest is the base mapping's." },
        "virtualPad": { "type": "boolean", "description": "Instead of keys, the game gets a virtual gamepad that the real pads feed; it stays when a real pad is swapped. The rest of the mapping is not used." },
        "passthrough": { "type": "boolean", "description": "The game sees the real pad too. Default false: trebucket takes the pad's input devices for itself and hides it from SDL and Wine in the game, so a game that reads pads does not act twice." }
      }
    },
    "padLayer": {
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "buttons": { "type": "object", "additionalProperties": { "$ref": "#/$defs/padAction" }, "description": "As in the base mapping; layer buttons cannot be nested." },
        "dpad": { "type": "string", "enum": ["arrows", "wasd", "none"] },
        "leftStick": { "$ref": "#/$defs/padStick" },
        "rightStick": { "$ref": "#/$defs/padStick" }
      }
    },
    "padAction": {
      "type": ["string", "object"],
      "description": "A key or combination (\"ctrl+s\", \"f5\", \"space\"), a mouse button (mouse_left, mouse_right, mouse_middle, mouse_back, mouse_forward), a wheel step (wheel_up, wheel_down, wheel_left, wheel_right) or none; `trebucket pad keys` lists the names. Keys are positions on a US keyboard, the layout in use decides the character. Or an object.",
      "additionalProperties": false,
      "properties": {
        "key": { "type": "string", "description": "The key, combination, mouse button or wheel step." },
        "turbo": { "type": "number", "minimum": 0, "maximum": 30, "description": "Pressed this many times per second while the button is held." },
        "toggle": { "type": "boolean", "description": "A press holds the key down until the next press." },
        "layer": { "type": "string", "minLength": 1, "description": "Instead of a key: while held, this layer (of layers) is on top." },
        "disc": { "type": ["string", "integer"], "description": "Instead of a key: changes the disc of a running game, as `trebucket disc` does: next, previous, eject or a disc number (as in {discN}). Wine only; DOSBox-X changes discs with its own Ctrl+F4." },
        "drive": { "type": "string", "pattern": "^[A-Za-z]:?$", "description": "With disc: the drive, when the version has several. Default: the drive of disc N, else the first." }
      }
    },
    "padStick": {
      "type": ["string", "object"],
      "description": "mouse (moves the pointer), wheel (scrolls), arrows, wasd, none, or an object.",
      "additionalProperties": false,
      "properties": {
        "mode": { "type": "string", "enum": ["mouse", "wheel", "keys", "none"], "description": "Default keys when a direction is given, else none." },
        "speed": { "type": "number", "minimum": 0, "maximum": 20000, "description": "mouse: pixels per second at full tilt (default 1200); wheel: steps per second (default 10)." },
        "deadzone": { "type": "number", "minimum": 0, "maximum": 0.9, "description": "Part of the range around the middle that is ignored. Default 0.15." },
        "threshold": { "type": "number", "minimum": 0.1, "maximum": 0.95, "description": "keys: how far the stick is pushed to press a direction's key. Default 0.5." },
        "up": { "$ref": "#/$defs/padAction" },
        "down": { "$ref": "#/$defs/padAction" },
        "left": { "$ref": "#/$defs/padAction" },
        "right": { "$ref": "#/$defs/padAction" }
      }
    },
    "command": {
      "type": "array", "minItems": 1, "items": { "type": "string" },
      "description": "argv of a command; never run through a shell."
    },
    "version": {
      "type": "object",
      "required": ["id", "executable"],
      "additionalProperties": false,
      "patternProperties": {
        "^player[1-9][0-9]*Mapping$": { "$ref": "#/$defs/gamepad", "description": "This version's mapping for player N, over the game's." }
      },
      "properties": {
        "id": { "type": "string", "pattern": "^[A-Za-z0-9][A-Za-z0-9._-]*$", "description": "Unique in the game; used as <game>:<id> in the CLI and in data/<id>." },
        "label": { "type": "string", "description": "Name shown instead of the id." },
        "runner": { "type": "string", "enum": ["native", "wine", "dosbox-x", "custom"], "description": "Default native. wine: runs Wine with executable as the Windows program and manages a prefix. dosbox-x and custom run like native and only label the version." },
        "executable": { "type": "string", "description": "Program to run. A name without '/' is looked up in the runners (Settings, `trebucket config runner`), then on PATH; a relative path is relative to workingDir. For runner wine: the Windows .exe." },
        "arguments": { "type": "array", "items": { "type": "string" }, "description": "Passed as is, never through a shell; placeholders are expanded." },
        "workingDir": { "type": "string", "description": "Default {root}." },
        "env": { "type": "object", "additionalProperties": { "type": "string" }, "description": "Variables set on top of the launcher's environment; placeholders are expanded." },
        "source": { "$ref": "#/$defs/source", "description": "Default: the game folder itself (folder mode)." },
        "pre": { "type": "array", "items": { "$ref": "#/$defs/command" }, "description": "Commands run before the game, in the same environment." },
        "post": { "type": "array", "items": { "$ref": "#/$defs/command" }, "description": "Commands run after the game has ended (before archive-mode changes are saved)." },
        "data": { "type": "string", "description": "Archive mode: default data dir. Default data/<version id>. With profiles each has its own: {profile} in the path is replaced by its id, else /<id> is added." },
        "dataRules": {
          "type": "array",
          "items": {
            "type": "object",
            "required": ["paths", "dir"],
            "additionalProperties": false,
            "properties": {
              "paths": { "type": "array", "minItems": 1, "items": { "type": "string" }, "description": "Globs on paths in the work dir." },
              "dir": { "type": "string", "description": "Data dir for matching paths, relative to the game folder; versions may share one (e.g. data/saves). Per profile as for data." }
            }
          },
          "description": "Archive mode: first rule whose glob matches a changed path decides its data dir. Globs are case-insensitive."
        },
        "exclude": { "type": "array", "items": { "type": "string" }, "description": "Archive mode: globs of paths that are never saved." },
        "external": {
          "type": "array",
          "description": "Archive mode: paths in the work dir that are symlinks to files outside it (e.g. a big music folder kept unpacked).",
          "items": {
            "type": "object",
            "required": ["path", "target"],
            "additionalProperties": false,
            "properties": {
              "path": { "type": "string", "description": "Path inside the work dir that is not extracted." },
              "target": { "type": "string", "description": "File or folder it is symlinked to." }
            }
          }
        },
        "checkpoints": { "type": "boolean", "description": "Archive mode: save changes while the game runs. Default true." },
        "checkpointWatch": { "type": "array", "items": { "type": "string" }, "description": "Archive mode: the folders live checkpoints watch, relative to the work dir, e.g. Saves or Data/Save* (* ? [..] per name, ** any depth). For games with very many folders, which would use up the inotify watches (fs.inotify.max_user_watches). Changes elsewhere are still saved when the game exits. Default: the whole work dir." },
        "processes": {
          "type": "object",
          "additionalProperties": false,
          "description": "Processes the session waits for besides the launched ones and what they start. Patterns are globs matched against a process's executable path, its argv[0] (Windows paths with \\ read as /) and its name, ignoring case, e.g. Game.exe or */bin/game.",
          "properties": {
            "waitFor": { "type": "array", "items": { "type": "string" }, "description": "For launchers that hand the game over to a program already running (a store client, a service) and exit: when the launched processes are gone, the session waits for processes matching these, of the same user and started since the launch." },
            "waitForSeconds": { "type": "integer", "minimum": 0, "description": "How long to look for a waitFor process after the launched ones exit. Default 30." },
            "ignore": { "type": "array", "items": { "type": "string" }, "description": "Processes started by the game that do not keep the session open (crash handlers, helpers left behind); when only they are left they are stopped (SIGTERM)." },
            "quitKeys": { "type": "array", "items": { "type": "string" }, "description": "Keys typed, in order, when the session is asked to stop (trebucket stop, Stop in the GUI or kiosk), before the game is sent SIGTERM: for programs that ignore SIGTERM or lose what they save on quitting, e.g. [\"esc\"] for MAME. Each is a key or a combination such as ctrl+f9 (`trebucket pad keys` lists the names). They go to the window that has the focus; the kiosk steps aside for the game first. Needs write access to /dev/uinput, as the gamepad mapping does." },
            "quitSeconds": { "type": "integer", "minimum": 1, "description": "How long the game has to quit after quitKeys before it is sent SIGTERM. Default 10." }
          }
        },
        "saveStates": {
          "type": ["object", "boolean"],
          "additionalProperties": false,
          "description": "Save game state and Load game state in the kiosk's PS menu, done by typing the emulator's keys (as processes.quitKeys). A shared library the version takes can give these (lib.json); what the version says goes over it, field by field, and false turns them off. Needs write access to /dev/uinput.",
          "properties": {
            "slots": { "type": "integer", "minimum": 1, "maximum": 99, "description": "How many slots the menu offers." },
            "save": { "type": "array", "items": { "type": ["string", "array"] }, "description": "Keys typed to save, in order, with {n} for the slot (1..slots) and {i} for the slot from 0, e.g. [\"shift+f{n}\"] or [\"{i}\", \"f5\"]; or one list of keys per slot. With select: the keys that save to the current slot." },
            "load": { "type": "array", "items": { "type": ["string", "array"] }, "description": "Keys typed to load, as save." },
            "select": {
              "type": "object",
              "additionalProperties": false,
              "description": "For emulators that only have next/previous slot keys: trebucket counts the current slot from start and moves it with these before save/load.",
              "properties": {
                "next": { "type": "string" },
                "previous": { "type": "string" },
                "start": { "type": "integer", "minimum": 1, "description": "The emulator's slot when it starts. Default 1." }
              }
            },
            "whilePaused": { "type": "boolean", "description": "The emulator saves and loads while paused. Default false: pauseKeys is typed first to resume it." },
            "files": { "type": "string", "description": "The state files: a glob relative to the game's tree (the work dir in archive mode) with {n} or {i} for the slot, {n:02} zero-padded, e.g. .trebucket-home/.config/PCSX2/sstates/*.{n:02}.p2s. The menu shows when each slot was saved, and a save is confirmed when its file changes." },
            "thumbnail": { "type": "string", "description": "A picture of the moment: zip:NAME for an entry in the state file (a zip), sidecar:.EXT for a file beside it with that extension." }
          }
        },
        "pauseKeys": { "type": "array", "items": { "type": "string" }, "description": "Keys that pause and resume the game (a toggle): typed when the PS menu opens over it and again when the menu goes back to it. Empty: no pausing. A shared library can give them." },
        "pause": { "type": "string", "enum": ["keys", "focus"], "description": "focus: the emulator pauses itself when it loses the focus, so pauseKeys is not typed. Default keys." },
        "workRoot": { "type": "string", "description": "Archive mode: where work dirs are created. Default from launcher settings." },
        "verifyBeforeLaunch": { "type": "boolean", "description": "Archive mode: check every layer's sha256 before building the work dir. Default false." },
        "keepBuild": { "type": "boolean", "description": "Archive mode: keep the work dir between launches (in the work root, as <game>@<version>) and rebuild it only when a layer or patch changes, is added or is removed, or the build settings change. Saves still go to the data dirs; changes made there by another machine are copied in before the game starts. Default false; new versions get true." },
        "home": { "type": "string", "enum": ["off", "xdg", "full"], "description": "Archive mode: keep the files a game writes to its home folder with the game's own (saved to the data dir, per profile, restored in the next build). xdg: XDG_CONFIG_HOME, XDG_DATA_HOME and XDG_STATE_HOME point into .trebucket-home/ in the work dir (.config, .local/share, .local/state); HOME stays. full: HOME is .trebucket-home/ too (XDG_CACHE_HOME stays the real cache, XAUTHORITY the real one). Default off." },
        "homeLinks": { "type": "array", "items": { "type": "string" }, "description": "With home xdg or full: paths relative to the real HOME linked into .trebucket-home/ (and never saved), e.g. .asoundrc or .config/pulse." },
        "patches": {
          "type": "array",
          "items": {
            "type": ["string", "object"],
            "minLength": 1,
            "required": ["path"],
            "additionalProperties": false,
            "properties": {
              "path": { "type": "string", "minLength": 1 },
              "strip": { "type": "integer", "minimum": 0, "description": "Text patches: leading path components dropped from the patch's paths (like patch -p). Default 1." },
              "file": { "type": "string", "minLength": 1, "description": "BPS patches (required): the work-dir file the patch changes, matched regardless of case. A patch made from an empty file creates it." },
              "skip": { "type": "array", "items": { "type": "string", "minLength": 1 }, "description": "RTPatch patches: work-dir files the patch leaves alone whatever they hold (matched regardless of case, / or \\), e.g. an exe a re-release changed, so the rest still applies." }
            },
            "description": "A path, or {path, strip} for a text patch, or {path, file} for a .bps patch. An RTPatch patch is a path, or {path, skip}."
          },
          "description": "Archive mode: patch files (relative to the game folder) applied in order after the work dir is built. Files ending in .bps are BPS patches, applied by trebucket and checked by CRC32 before and after. Files ending in .rtp or .exe are RTPatch patches (a self-applying .exe is read, never run): each file the patch names is matched by size and checksum against every version the patch knows, patched if it is a known source, left alone if already patched or listed in skip and skipped if missing; any other version fails the patch; a record path whose folder is not in the work dir lands on the file of that name at the top (variant folders such as 1\\GAME.exe). Only MODIFY records with one source are supported. Anything else is a unified diff or git diff (binary hunks included), applied by trebucket with every context line matching and paths matched regardless of case. Each patch applies all or nothing."
        },
        "isMultiplayer": { "type": ["boolean", "string"], "enum": [false, "hotSeat", "split"], "description": "This version's, over the game's." },
        "maxPlayers": { "type": "integer", "minimum": 1, "description": "This version's, over the game's." },
        "network": { "type": "boolean", "description": "This version's, over the game's (see the top-level network)." },
        "gamepad": { "$ref": "#/$defs/gamepad", "description": "This version's gamepad mapping, over the game's (see the top-level gamepad). false: this version is not mapped even when the game is." },
        "wine": { "$ref": "#/$defs/wine", "description": "Only for runner wine." },
        "discs": {
          "type": "array",
          "items": { "$ref": "#/$defs/disc" },
          "description": "CDs and DVDs in drives, in order. Wine: the drive is a CD-ROM holding the files of the inserted disc's data track (taken out of the image into the disc cache once), with the disc's label and serial number. Other runners get the images through placeholders: {disc} (the inserted disc of the first drive), {disc1}…{disc99} (by place in this list), {discs} (every image of the first drive in double quotes, the inserted one first, for a command line such as \"imgmount d {discs} -t cdrom\"), and {disc_e}/{discs_e} for drive e. The cache is never saved with the game: archive mode keeps it beside the build in the work root (<game>@<version>.discs), folder mode in disc-cache/<version> of the game folder."
        },
        "keepDataTrackCache": { "type": "boolean", "description": "Keep the disc cache between launches. Default true; false deletes it when the game exits. Removing the kept build deletes it either way." }
      }
    },
    "disc": {
      "type": "object",
      "required": ["image"],
      "additionalProperties": false,
      "properties": {
        "image": { "type": "string", "minLength": 1, "description": "An .iso, a .cue (with the files it names beside it), an .mds (with its .mdf), or a bare .bin/.img/.mdf: relative to the game folder, or a path inside archive." },
        "label": { "type": "string", "minLength": 1, "description": "What the disc is called where it is changed (window, kiosk, trebucket disc), such as \"Play disc\". Default: the image's file name without its extension." },
        "archive": { "type": "string", "minLength": 1, "description": "A .zip or .7z in the game folder that holds the image (and the files a .cue or .mds names, in the same folder of the archive). Taken out into the disc cache." },
        "encoding": { "type": "string", "description": "Charset of ZIP names without the UTF-8 flag. Default CP437." },
        "drive": { "type": "string", "pattern": "^[a-yA-Y]$", "description": "Drive letter, not c. Default d. Wine: must not also be in wine.drives." },
        "inserted": { "type": "boolean", "description": "In the drive at launch; at most one per drive. Default: the drive's first disc." }
      }
    },
    "source": {
      "type": "object",
      "required": ["type"],
      "additionalProperties": false,
      "properties": {
        "type": { "type": "string", "enum": ["folder", "archive", "layers"], "description": "layers: the work dir is built from source.layers, applied in order." },
        "path": { "type": "string", "description": "Folder or archive (.zip or .7z), relative to the game folder. Default '.' for folders." },
        "layers": {
          "type": "array",
          "minItems": 1,
          "items": { "$ref": "#/$defs/layer" },
          "description": "type layers: archives and folders applied in order. Files replace files and folders merge; above the first layer a path matches an existing one regardless of case, keeping the existing spelling."
        },
        "sha256": { "type": "string", "pattern": "^[0-9a-f]{64}$", "description": "Archive checksum for verify." },
        "contentHash": { "type": "string", "pattern": "^[0-9a-f]{64}$", "description": "Hash of the files the archive holds, for verify: survives a repack (verify --store writes it)." },
        "extractor": { "type": "array", "minItems": 1, "items": { "type": "string" }, "description": "Archive: an outside program that unpacks the file instead of trebucket (for formats it does not read), without a shell: {in} is the file, {out} an empty folder it fills, {gamedir} the game folder. What it puts in {out} is laid over the work dir like a folder layer. Default: the one set for the file extension with trebucket config extractor, if any. verify checks only the sha256 of such a layer." },
        "encoding": { "type": "string", "description": "Charset of ZIP names without the UTF-8 flag. Default CP437. Not used for 7z (names are Unicode)." },
        "readOnly": { "type": "boolean", "description": "chmod a-w the archive before launch." },
        "maxSize": { "type": "integer", "minimum": 1, "description": "Extraction limit in bytes. Default 64 GiB." },
        "maxFiles": { "type": "integer", "minimum": 1, "description": "Extraction limit in entries. Default 1000000." }
      }
    },
    "layer": {
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "type": { "type": "string", "enum": ["archive", "folder"], "description": "Default: archive for .zip/.7z paths, with an extractor, or with an extension that has one set (trebucket config extractor); folder otherwise." },
        "path": { "type": "string", "description": "Relative to the game folder. Required unless lib is given." },
        "lib": { "type": "string", "pattern": "^[a-z0-9][a-z0-9._+-]{0,63}$", "description": "A shared library (trebucket lib list) instead of a path: its files are the layer, its DLL overrides and registry files go to the version. Layers mode only." },
        "version": { "type": "string", "pattern": "^[0-9A-Za-z][0-9A-Za-z._+-]{0,63}$", "description": "With lib: the library version. Default: the newest installed." },
        "sha256": { "type": "string", "pattern": "^[0-9a-f]{64}$", "description": "Archive checksum for verify." },
        "contentHash": { "type": "string", "pattern": "^[0-9a-f]{64}$", "description": "Hash of the files the layer contributes (after strip/include/exclude), for verify: survives a repack, and works for folder layers too." },
        "encoding": { "type": "string", "description": "Charset of ZIP names without the UTF-8 flag. Default CP437." },
        "extractor": { "type": "array", "minItems": 1, "items": { "type": "string" }, "description": "Archive: an outside program that unpacks the file instead of trebucket (for formats it does not read), without a shell: {in} is the file, {out} an empty folder it fills, {gamedir} the game folder. What it puts in {out} is laid over the work dir like a folder layer. Default: the one set for the file extension with trebucket config extractor, if any. verify checks only the sha256 of such a layer." },
        "strip": { "type": "integer", "minimum": 0, "description": "Leading path components dropped (an archive with a top folder: 1)." },
        "into": { "type": "string", "description": "Subfolder of the work dir the layer goes into." },
        "include": { "type": "array", "items": { "type": "string" }, "description": "Globs on the stripped path; only matching entries are used. Case-insensitive; a pattern without / matches the name at any depth." },
        "exclude": { "type": "array", "items": { "type": "string" }, "description": "Globs on the stripped path of entries left out." },
        "track": { "type": "array", "items": { "type": "string" }, "description": "Folder layers of a kept build (keepBuild): globs on the stripped path of the files whose change means a rebuild. Default: every file the layer contributes. For a folder the game also writes into (logs, saves), name just the files that matter, e.g. the executable." }
      }
    },
    "wine": {
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "binary": { "type": "string", "description": "A runner name (Settings, `trebucket config runner`), a wine executable or a wine/Proton build folder. Default: the runner wine, else wine on PATH." },
        "prefix": { "type": "string", "description": "game (default), version, or a path to an existing prefix." },
        "arch": { "type": "string", "enum": ["win64", "win32"], "description": "WINEARCH of a new prefix. Default win64." },
        "drives": {
          "type": "object",
          "additionalProperties": {
            "type": "object",
            "required": ["path"],
            "additionalProperties": false,
            "properties": {
              "path": { "type": "string", "description": "Folder the letter points at (a symlink in the prefix's dosdevices); placeholders are expanded." },
              "type": { "type": "string", "enum": ["hd", "cdrom", "floppy", "network"], "description": "Drive type Windows reports, set in the prefix's registry. Default: left to Wine." }
            }
          },
          "description": "Drive letter (a-y, not c) -> mapping. Re-applied on every launch."
        },
        "registry": { "type": "array", "items": { "type": "string" }, "description": ".reg files in the game folder; imported on creation and when changed." },
        "saveDirs": { "type": "array", "items": { "type": "string" }, "description": "Paths relative to the Wine user profile (drive_c/users/<user>, or drive_c/users/steamuser with a Proton build), e.g. AppData/Roaming/Studio, linked out of the prefix." },
        "dllOverrides": { "type": "array", "items": { "type": "string" }, "description": "e.g. ddraw=n,b" },
        "debug": { "type": "string", "description": "WINEDEBUG; default fixme-all." },
        "waitWineserver": { "type": "boolean", "description": "Also wait for wineserver -w before the game counts as ended. Default true." },
        "registryCapture": { "type": "string", "enum": ["off", "all", "listed"], "description": "Save what the game changes in the registry (HKCU and HKLM) as registry.reg in the version's data dir (per profile; folder mode: wine-saves/registry.reg) and import it before the next launch; what an earlier capture imported is put back first, so profiles and versions sharing a prefix each see their own. all: every key except the ones Wine itself keeps changing (devices, fonts, drives, Software\\Wine) - for finding out what a game uses; the session log lists the keys. listed: only registryKeys. Default off. Needs waitWineserver." },
        "registryKeys": { "type": "array", "items": { "type": "string" }, "description": "For registryCapture listed: keys captured with everything below them, e.g. HKCU\\Software\\Studio\\Game or HKLM\\Software\\Studio (also matches Software\\Wow6432Node\\Studio)." },
        "registryIgnore": { "type": "array", "items": { "type": "string" }, "description": "Keys never captured, with everything below them." }
      }
    }
  }
})json";

QJsonObject trebucketSchema()
{
    static const QJsonObject s = QJsonDocument::fromJson(QByteArray(kSchemaText)).object();
    return s;
}

QJsonObject Issue::toJson() const
{
    return QJsonObject{{QStringLiteral("level"), level == Error ? QStringLiteral("error") : QStringLiteral("warning")},
                       {QStringLiteral("path"), path},
                       {QStringLiteral("message"), message}};
}

static QString typeOf(const QJsonValue &v)
{
    switch (v.type()) {
    case QJsonValue::Null: return QStringLiteral("null");
    case QJsonValue::Bool: return QStringLiteral("boolean");
    case QJsonValue::Double: {
        const double d = v.toDouble();
        return (d == double(qint64(d))) ? QStringLiteral("integer") : QStringLiteral("number");
    }
    case QJsonValue::String: return QStringLiteral("string");
    case QJsonValue::Array: return QStringLiteral("array");
    case QJsonValue::Object: return QStringLiteral("object");
    default: return QStringLiteral("undefined");
    }
}

// The schema of the first pattern matching `key`.
static const QJsonObject *patternFor(const QList<std::pair<QRegularExpression, QJsonObject>> &patterns, const QString &key)
{
    for (const auto &p : patterns)
        if (p.first.match(key).hasMatch())
            return &p.second;
    return nullptr;
}

static bool typeMatches(const QString &want, const QString &have)
{
    return want == have || (want == QLatin1String("number") && have == QLatin1String("integer"));
}

static QString child(const QString &path, const QString &seg)
{
    return path.isEmpty() ? seg : path + QLatin1Char('.') + seg;
}

static void validate(const QJsonValue &v, const QJsonObject &schema, const QJsonObject &root, const QString &path,
                     Issues &out)
{
    if (schema.contains(QLatin1String("$ref"))) {
        const QString ref = schema.value(QLatin1String("$ref")).toString();
        const QString prefix = QStringLiteral("#/$defs/");
        const QJsonObject def = root.value(QLatin1String("$defs")).toObject().value(ref.mid(prefix.size())).toObject();
        validate(v, def, root, path, out);
        return;
    }
    const QString have = typeOf(v);
    if (schema.contains(QLatin1String("type"))) {
        const QJsonValue t = schema.value(QLatin1String("type"));
        QStringList wants;
        if (t.isArray())
            for (const QJsonValue &x : t.toArray())
                wants << x.toString();
        else
            wants << t.toString();
        bool ok = false;
        for (const QString &w : wants)
            ok = ok || typeMatches(w, have);
        if (!ok) {
            out.append({Issue::Error, path, QStringLiteral("expected %1, got %2").arg(wants.join(QLatin1String(" or ")), have)});
            return;
        }
    }
    if (schema.contains(QLatin1String("enum"))) {
        const QJsonArray e = schema.value(QLatin1String("enum")).toArray();
        if (!e.contains(v)) {
            QStringList opts;
            for (const QJsonValue &x : e)
                opts << QString::fromUtf8(QJsonDocument(QJsonArray{x}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
            out.append({Issue::Error, path, QStringLiteral("must be one of %1").arg(opts.join(QLatin1String(", ")))});
        }
    }
    if (v.isString()) {
        const QString s = v.toString();
        if (schema.contains(QLatin1String("minLength")) && s.size() < schema.value(QLatin1String("minLength")).toInt())
            out.append({Issue::Error, path, QStringLiteral("must not be empty")});
        if (schema.contains(QLatin1String("pattern"))) {
            const QRegularExpression re(schema.value(QLatin1String("pattern")).toString());
            if (!re.match(s).hasMatch())
                out.append({Issue::Error, path, QStringLiteral("must match %1").arg(re.pattern())});
        }
    }
    if (v.isDouble()) {
        const double d = v.toDouble();
        if (schema.contains(QLatin1String("minimum")) && d < schema.value(QLatin1String("minimum")).toDouble())
            out.append({Issue::Error, path, QStringLiteral("must be >= %1").arg(schema.value(QLatin1String("minimum")).toDouble())});
        if (schema.contains(QLatin1String("maximum")) && d > schema.value(QLatin1String("maximum")).toDouble())
            out.append({Issue::Error, path, QStringLiteral("must be <= %1").arg(schema.value(QLatin1String("maximum")).toDouble())});
    }
    if (v.isArray()) {
        const QJsonArray a = v.toArray();
        if (schema.contains(QLatin1String("minItems")) && a.size() < schema.value(QLatin1String("minItems")).toInt())
            out.append({Issue::Error, path, QStringLiteral("needs at least %1 item(s)").arg(schema.value(QLatin1String("minItems")).toInt())});
        if (schema.contains(QLatin1String("items"))) {
            const QJsonObject is = schema.value(QLatin1String("items")).toObject();
            for (int i = 0; i < a.size(); ++i) {
                QString seg = QString::number(i);
                if (a.at(i).isObject()) {
                    const QString id = a.at(i).toObject().value(QLatin1String("id")).toString();
                    if (!id.isEmpty())
                        seg = id;
                }
                validate(a.at(i), is, root, child(path, seg), out);
            }
        }
    }
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        const QJsonObject props = schema.value(QLatin1String("properties")).toObject();
        for (const QJsonValue &r : schema.value(QLatin1String("required")).toArray())
            if (!o.contains(r.toString()))
                out.append({Issue::Error, child(path, r.toString()), QStringLiteral("required field is missing")});
        const QJsonValue addl = schema.value(QLatin1String("additionalProperties"));
        const QJsonObject patternProps = schema.value(QLatin1String("patternProperties")).toObject();
        QList<std::pair<QRegularExpression, QJsonObject>> patterns;
        for (auto it = patternProps.begin(); it != patternProps.end(); ++it)
            patterns.append({QRegularExpression(it.key()), it.value().toObject()});
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (props.contains(it.key())) {
                validate(it.value(), props.value(it.key()).toObject(), root, child(path, it.key()), out);
            } else if (const QJsonObject *byPattern = patternFor(patterns, it.key())) {
                validate(it.value(), *byPattern, root, child(path, it.key()), out);
            } else if (addl.isBool() && !addl.toBool()) {
                out.append({Issue::Error, child(path, it.key()), QStringLiteral("unknown field")});
            } else if (addl.isObject()) {
                validate(it.value(), addl.toObject(), root, child(path, it.key()), out);
            }
        }
    }
}

static bool allowsType(const QJsonObject &node, const char *type)
{
    const QJsonValue t = node.value(QLatin1String("type"));
    if (t.isUndefined())
        return true;
    if (t.isArray())
        return t.toArray().contains(QLatin1String(type));
    return t.toString() == QLatin1String(type);
}

QJsonObject schemaResolve(const QJsonObject &node)
{
    QJsonObject out = node;
    const QJsonObject defs = trebucketSchema().value(QLatin1String("$defs")).toObject();
    while (out.contains(QLatin1String("$ref")))
        out = defs.value(out.value(QLatin1String("$ref")).toString().section(QLatin1Char('/'), -1)).toObject();
    return out;
}

std::optional<QJsonObject> schemaChild(const QJsonObject &nodeIn, const QString &key)
{
    const QJsonObject node = schemaResolve(nodeIn);
    if (!allowsType(node, "object"))
        return std::nullopt;
    const QJsonObject props = node.value(QLatin1String("properties")).toObject();
    if (props.contains(key))
        return schemaResolve(props.value(key).toObject());
    const QJsonObject patterns = node.value(QLatin1String("patternProperties")).toObject();
    for (auto it = patterns.begin(); it != patterns.end(); ++it)
        if (QRegularExpression(it.key()).match(key).hasMatch())
            return schemaResolve(it.value().toObject());
    const QJsonValue addl = node.value(QLatin1String("additionalProperties"));
    if (addl.isObject())
        return schemaResolve(addl.toObject());
    if (addl.isBool() && !addl.toBool())
        return std::nullopt;
    return QJsonObject();
}

std::optional<QJsonObject> schemaItem(const QJsonObject &nodeIn)
{
    const QJsonObject node = schemaResolve(nodeIn);
    if (!allowsType(node, "array") || !node.contains(QLatin1String("type")))
        return std::nullopt;
    return schemaResolve(node.value(QLatin1String("items")).toObject());
}

Issues validateValue(const QJsonValue &v, const QJsonObject &node, const QString &path)
{
    Issues out;
    validate(v, node, trebucketSchema(), path, out);
    return out;
}

Issues validateSchema(const QJsonObject &doc)
{
    Issues out;
    const QJsonObject s = trebucketSchema();
    validate(doc, s, s, QString(), out);
    return out;
}

} // namespace tb
