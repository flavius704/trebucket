<!-- SPDX-License-Identifier: EUPL-1.2 -->
# trebucket guide

How trebucket works and how to use it, part by part. The [README](../README.md) says what it is and how to build and install it; the reference documents are [trebucket.json](trebucket-json.md), [the command line](cli.md) and [projectile scripts](projectile-syntax.md).

## Quick start

A Windows game from GOG as an example, with a fan patch on top.

**1. Tell trebucket where Wine is**, unless `wine` is on your PATH:

```sh
trebucket config runner wine /opt/wine-stable/bin/wine
```

**2. Make a folder for the game** and put the game's archives in it. One folder
per game; the archives stay packed.

```sh
mkdir -p ~/games/mygame
cp mygame-gog.7z fanpatch-1.2.zip ~/games/mygame/
```

**3. Create the entry.** `new` writes `~/games/mygame/trebucket.json` and adds
the folder to the library.

```sh
trebucket new ~/games/mygame --title "My Game" --template wine \
    --source mygame-gog.7z --executable GAME.EXE
trebucket validate my-game
```

`validate` checks that GAME.EXE is really in the archive. If the archive
has a top folder (`Game/GAME.EXE`), point the version into it with
`trebucket set my-game versions.main.workingDir '{root}/Game'`; a layer can
also drop the folder, as in the next step.

**4. Add a patched version.** `version add` copies the default version and
merges a JSON patch into the copy. This one builds the work dir from two
layers: the GOG archive without its top folder, then the fan patch over it.

```sh
trebucket version add my-game:patched --label "Fan patch 1.2" --patch - <<'EOF'
{"source": {"type": "layers", "path": null,
            "layers": [{"path": "mygame-gog.7z", "strip": 1},
                       {"path": "fanpatch-1.2.zip"}]}}
EOF
trebucket validate my-game
```

**5. Pin the archives.** This stores the sha256 and the content hash of every
layer in `trebucket.json`. From then on, `trebucket verify my-game:patched`
tells you whether the files are still the same ones.

```sh
trebucket verify my-game --store
trebucket verify my-game:patched --store
```

**6. Play.** Double-click the game in the window, or:

```sh
trebucket launch my-game:patched
```

Saves go to `~/games/mygame/data/patched`, and the Wine prefix goes to
`~/.local/share/trebucket/wine/my-game`. To see what the game wrote, and to
go back to a clean game:

```sh
trebucket data my-game:patched
trebucket data my-game:patched --reset --yes   # moves the data dir aside, nothing is deleted
```

That's it. `trebucket show my-game` lists everything about the game, and
`trebucket cmdline my-game:patched` prints the exact command that will run.

## How a game runs

Each version of a game picks one of three sources (`source.type` in its
`trebucket.json`). They can be mixed freely within one game.

| Mode | What happens at launch | Where the game's writes go |
|---|---|---|
| **folder** | Nothing is built: the game runs in place from a folder (the game folder itself by default), like any other launcher. | Into that folder, as with a normal install. There is no data dir, so there are no checkpoints and no reset. |
| **archive** | One `.zip` or `.7z` is extracted into a work dir and the game runs from there. | Compared against the archive at exit (and at checkpoints while it runs), and the changes are saved to the version's data dir. The archive is never written to. |
| **layers** | Several archives and folders are laid over each other into a work dir, then patches are applied on top. | As in archive mode. |

**Folder mode** suits games that are already installed or unpacked, and
big files that an emulator or engine reads directly (disc images, ROM
zips), since nothing is copied. You still get the table, runners, Wine
prefixes, logs, play time and the run lock. For Wine games, `saveDirs` are
linked into `wine-saves/` in the game folder.

**Archive and layers mode** are where trebucket differs from other
launchers: the archives stay packed and untouched, and the data dir holds
only what the game wrote. Reset it and you have a clean game again. Two
options make them practical for big games:

- `keepBuild` keeps the work dir between launches and rebuilds it only
  when a source changes (see `trebucket help build`). New archive and
  layers versions get it switched on.
- `external` leaves large static files (a CD image next to the archive)
  out of the extraction and links them into the work dir instead.

Every mode runs `executable` with `arguments` through a runner: `native`
for Linux programs and anything else (DOSBox, emulators, scripts), or
`wine`, which also manages the prefix. `{root}` in arguments and paths is
the folder the game runs from, whichever mode is used.

## Disc images

Games that read their CD (videos, music, a copy check) can be given the
image of that CD instead of a folder that pretends to be one. A version
lists its discs, in order:

```json
"discs": [
  {"archive": "discs.7z", "image": "CD1/game.cue"},
  {"archive": "discs.7z", "image": "CD2/game.cue", "inserted": true},
  {"image": "Music.iso", "drive": "e"}
]
```

- `image` is an `.iso`, a `.cue` (with the files it names beside it), an
  `.mds` (with its `.mdf`) or a bare `.bin`/`.img`/`.mdf`. With `archive`
  it is a path inside that zip or 7z, and the files a cue or mds names are
  taken from the same folder of the archive.
- `drive` is the letter, `d` by default. A drive can hold several discs.
  The one marked `inserted` is in it at launch, otherwise the first.
- `label` is the name the disc goes by in disc menus (`"Install"`,
  `"Play"`); without it the image's file name is used.
- Under **Wine** the drive is a CD-ROM holding the files of the inserted
  disc's data track, with the label and serial number Windows would read
  off the real disc (the Joliet name when the disc has one). Wine's own
  `wine.drives` cannot use the same letter.
- **Other runners** get the image paths through placeholders in
  `arguments` and the other launch fields:

  | Placeholder | Is |
  |---|---|
  | `{disc}` | the inserted disc of the first drive |
  | `{disc2}` | the second disc of the list (`{disc1}`…`{disc99}`) |
  | `{discs}` | every image of the first drive, each in double quotes, the inserted one first |
  | `{disc_e}`, `{discs_e}` | the same for drive E |

  So DOSBox-X mounts the whole set with
  `"arguments": ["-c", "imgmount d {discs} -t iso"]`, and its swap key
  goes through them. A placeholder for a disc that is not there stops the
  launch with an error rather than passing an empty argument.

What is taken out of the images goes to the **disc cache**: the images
themselves when they are packed (runners need a real file), and for Wine
the data track's files. The cache is filled at the first launch and
reused afterwards. A disc is taken out again when its image or archive
changes (size or modification time), when a part of the cache was deleted,
and its folder goes when the disc leaves the list. If the sources cannot be
reached (the NAS is off), the game plays from the cache.

- Archive and layers mode keep the cache beside the build in the work
  root, as `<game>@<version>.discs`. It is never in the work dir, so it is
  neither saved nor compared, and it is deleted with the kept build.
- Folder mode keeps it in `disc-cache/<version>` in the game folder. An
  unpacked image used by a runner other than Wine needs no cache at all.
- `"keepDataTrackCache": false` deletes the cache when the game exits, for
  big discs that should not take up space between launches.

### CD audio under Wine

Games play CD music by asking Windows' MCI `cdaudio` device to play a
track, and Wine's own driver can only play a real drive. So trebucket puts
its own driver, `trbcda.dll`, in the prefix of every version with discs
and makes it the `cdaudio` device. It plays the audio tracks straight out
of the image files (raw 2352-byte sectors, as a cue+bin or mds+mdf keeps
them), through Wine's sound output.

- The cache writes `.trebucket-cd` beside the data track's files on each
  disc: the table of contents and the files each track is in. The driver
  reads it from the drive at every command, so it always sees the disc
  that is in the drive.
- It answers what a game asks: the number of tracks, their types,
  lengths and positions in every time format, play from/to, pause, resume,
  seek and stop. A play that runs to its end notifies the game, as
  Windows does (Wine's own driver never does, which leaves some games
  waiting for the next track forever).
- Without a sound device the tracks still take their time, so a game
  that waits for one to finish carries on.
- CD volume is not supported (mixer settings for the CD line); the music
  plays at the volume of Wine's sound output.
- Only prefixes trebucket made get the driver. When a version loses its
  discs, Wine's own `mcicda.dll` is put back. An explicit `wine.prefix`
  that trebucket did not create is left alone, with a warning at launch
  if its discs have audio tracks.
- A `.cue` whose tracks are WAVE or MP3 files has no table here: such a
  disc gets its data track but no music under Wine. Rip it as cue+bin.

Runners that read the image (DOSBox-X) play the audio tracks themselves.

### Changing the disc

When a game asks for the next CD, change it while the game runs:

- **Window:** the *Disc* button on the running bar, or *Disc* in the
  game's context menu. Each drive lists its discs, the inserted one
  ticked, and *Eject*.
- **Kiosk:** *Change disc* in the menu PS brings up while a game is in
  front.
- **Command line:** `trebucket disc <game>` lists the drives and what is
  in them; `trebucket disc <game> next` (or `previous`, `eject`, a disc
  number) changes it. `--drive e` picks the drive when there are several;
  a disc number finds its own drive.
- **Gamepad:** a button mapped to `{"disc": "next"}` (or `"previous"`,
  `"eject"`, a number, with `"drive": "e"` for another drive).
- **MCP:** the `disc` tool does the same as the command.

`next` and `previous` go round the drive's discs. A change first leaves the
drive empty for two seconds, as a real swap would, so a game that polls
the drive notices the disc went out before the new one comes in.

Under Wine the change goes through `trbdisc.exe`, a small helper installed
with `trbcda.dll`: it asks Wine's mount manager to define the drive again
on the new disc's files, which is what makes Windows read the new label
and serial number (the mount manager keeps them from when the drive was
defined). Without the helper (built without mingw) trebucket only
re-points the drive and warns that the label stays the old disc's; games
that check the label then still ask for the other disc.

Runners that read the images themselves change the disc themselves:
DOSBox-X swaps through the images given to `imgmount` with Ctrl+F4.
trebucket shows which disc was in at launch but cannot follow the swaps.

## Profiles

When several people share one library (say, a family with the config folder
and the games on a NAS), each of them can have a profile. A profile has its
own saves (the data dir of each archive or layers version gets a
`<profile>/` folder), play time (`stats.<profile>.json`) and screenshots
(`Screenshots/<profile>/`). Paths can use `{profile}` where the default
place doesn't fit.

- The profiles are listed in `profiles.json` in the config folder. Without
  that file trebucket works as before.
- With one profile, it is used without asking. With two or more, the
  window and the kiosk ask who is playing, and nothing starts until
  someone is picked.
- Which profile plays is chosen per machine. The choice is kept in
  `~/.config/trebucket/trebucket.conf` and never in a moved config folder.
  `--profile NAME` (or `$TREBUCKET_PROFILE`) overrides it for one command.
- The first profile you add takes over the saves, play time and
  screenshots the library already has. If the last profile is removed,
  they go back.
- Two profiles can play the same game at the same time on two machines.
  One profile plays a game on one machine at a time, and one machine runs
  one session of a game.
- When the profile changes on one machine, the kept build is reused: the
  files the previous profile changed are restored from the sources first.
- Folder-mode versions write into their folder, so they are not split by
  profile. Their play time and screenshots still are.

Manage profiles in Settings → Profiles, with `trebucket profile`
(`list`, `add`, `remove`, `rename`, `passwd`, `admin`, `use`) or through the
MCP `profile_*` tools. Passwords are stored as salted PBKDF2 hashes. They
are not asked for on the machine itself; they are meant for playing from
another machine, which is still to come. Each entry also has an `avatar`
field, which is reserved for now.

## Playing away from the share

When the config folder is set with `trebucket config dir` (or in Settings)
rather than `$TREBUCKET_CONFIG_DIR`, trebucket keeps a copy of it in
`~/.config/trebucket/local_copy/`. The copy holds the config folder, every
game's `trebucket.json`, play time and cover, and the saves of the versions
kept-built on this machine.

- If the config folder or a game folder cannot be reached (the NAS is off,
  the laptop is away), trebucket reads the copy instead. Kept builds still
  launch, and their saves, play time, logs and screenshots go into the
  copy. Anything that needs the sources (a new build, a version without a
  kept build) waits until the share is back. An empty mount point counts
  as unreachable.
- Other machines are not locked out of a game played offline.
- The copy is synced at every CLI command, before and after each session,
  at start and every minute in the window and the kiosk, and with
  `trebucket sync`.
- A file that changed on one side only is copied to the other. Play time,
  `deleted.txt` and the library are merged when both changed. Any other
  file keeps the share's version, and this machine's is saved next to it
  as a conflict copy (`<file>.conflict-<host>-<time>`, or under
  `conflicts/` in a data dir).
- Pick which version stays in the window (the "sync conflicts" button in
  the status bar), with `trebucket sync status` and
  `trebucket sync resolve <n|all> --use-local|--keep`, or through the MCP
  `sync_*` tools. The kiosk only shows that there are some.
- The config folder cannot be switched while it is offline.

## Writes outside the work dir

Some games keep their settings outside their own folder: Linux games under
`~/.config` or `~/.local/share`, Windows games in the registry. Both are
off by default, and both work per profile.

- `home` (archive and layers mode). `xdg` points `XDG_CONFIG_HOME`,
  `XDG_DATA_HOME` and `XDG_STATE_HOME` into `.trebucket-home/` in the work
  dir, so whatever is written there is saved with the rest of the game's
  data. `full` also moves `HOME`. `homeLinks` lists paths (`.Xauthority`,
  `.asoundrc`) that stay linked to the real home, and
  `XDG_CACHE_HOME` always stays the real one.
- `wine.registryCapture` records what a Wine game changes in the registry
  and imports it again before the next launch. `all` keeps every key that
  changed apart from those Wine itself keeps rewriting, which is handy for
  finding out what a game really uses. `listed` keeps only `registryKeys`
  (a key and everything below it; the Wow6432Node twin counts too).
  `registryIgnore` is never kept. The changes are stored as `registry.reg`
  (regedit's format) in the data dir, or in `wine-saves/` in folder mode.
  Before each launch with capture on, the prefix is first put back as it
  was before any capture, so a profile never sees another one's values and
  a key dropped from the list doesn't linger. This needs `waitWineserver`, which is on by default.

## Keeping games off the network

With "Don't let games reach the network" (Settings → General, the kiosk's
Settings → System, or `trebucket config game-network block`), every game
starts cut off: no internet and no LAN, only loopback (127.0.0.1 still
works, for a game that talks to itself). trebucket, the Wine prefix setup,
pre and post programs and the rest of the system keep the network.

The game gets a network namespace of its own, inside a user namespace, so
no root and no setup are needed. The kernel has to allow unprivileged user
namespaces (`CONFIG_USER_NS` and `CONFIG_NET_NS`; some distributions turn
them off with a sysctl or AppArmor). Where it doesn't, a game refuses to
start rather than start connected.

A game can also say it for itself in trebucket.json, as a whole or per
version (a version's over its game's):

```json
{ "network": false }
```

`false` cuts it off even when the setting lets games reach the network, for
the one game that phones home. `true` asks for the network: with the block
on, that counts only when "Let a game's own config give it the network" is
ticked too (`trebucket config game-network-override on`). The edit dialog
has it as Network on the General tab and on each version, and the kiosk
marks a version that starts cut off with a struck-through globe.
`trebucket launch --network=on|off` goes over both for one launch, by the
same rules. The session log says which of them counted.

Under Wine the sockets are opened by the wineserver, not the game, so a
wineserver of the prefix still running from outside (the prefix setup
leaves it up for a few seconds) is stopped before the game starts.

It is meant against telemetry and phoning home, not as a sandbox. The game
still talks to the desktop through local sockets (X, Wayland, audio,
D-Bus), so it could ask a program outside to fetch something, and it can
read and write everything you can.

## When a session ends

A session lasts until the game and every process it started have exited,
however they were started (double forks included). Two per-version options
cover the cases where that is wrong:

- `processes.waitFor` lists programs the game hands over to but which are
  not its children, typically a launcher that asks an already running
  client (a store client, a second Wine session) to start the real game.
  When the session's own processes are gone, trebucket looks for matching
  processes of yours started after the launch and waits while any run. It
  gives up after `waitForSeconds` (30 by default) if none shows up.
- `processes.ignore` lists helpers the game leaves running (an updater, a
  crash reporter, a tray icon). Once only those are left they are stopped
  and the session ends.

Both take globs matched against the program path, its name and, for Wine
programs, the Windows path (`*/Launcher.exe`, `crashpad_handler`).

Stopping a game (`trebucket stop`, Stop in the window, Quit in the kiosk)
sends it SIGTERM, and SIGKILL 5 seconds later if it is still there. Some
programs ignore SIGTERM, or lose what they save on quitting when killed
(MAME's nvram, an emulator's config). For those, `processes.quitKeys` lists
keys typed first, as a player would, through a keyboard of the session's
own on `/dev/uinput` (the gamepad rule's access); SIGTERM follows
`quitSeconds` (10 by default) later if the game has not exited:

```json
"processes": { "quitKeys": ["esc"] }
```

The keys go to the window that has the focus. The kiosk and the window
step aside for the game before they are typed; a stop from a terminal
types them into whatever has the focus then. Asking to stop a second time
skips the wait.

While a game runs, checkpoints in archive and layers mode watch the whole
work dir with inotify. If the system's watch limit is reached they fall
back to a full comparison every minute. `checkpointWatch` limits the watch
to the folders a game saves to (`Saves`, `users/*/Saved Games`), which is
lighter for games with many folders; the comparison itself still covers
everything.

## The kiosk

`trebucket kiosk` is the library on a TV, driven by a gamepad or the
keyboard: a grid of covers, a side menu, and a page per game, with the
clock in the top right corner. The menu has three buttons at the top,
power (sleep, restart, power off, quit the kiosk), settings and search (an
on-screen keyboard for the pad), then all games, recently played,
favourites, the last search and one entry per platform. Sleep, restart and
power off go through logind or elogind, are offered only when it allows
them, and each asks first. Platforms come from
the games' `platform`, split on `/`, so `Windows / Linux` is listed under
both. A game's page has its versions to play, a favourite toggle, the
notes, the screenshots and the manuals and other links (PDFs, text and
pictures open full screen, scrolled and paged with the pad). Pressing PS
(and letting go) while a game is in front brings the kiosk back with a menu:
back to the game, save or load a game state (see below), stop it, change
its disc (a version with discs, under Wine), or stay.

The volume of the default output goes up and down in 5% steps (to 100%) with
Ctrl+Alt+↑/↓, Ctrl+Alt+M mutes, and the keyboard's own volume keys work too.
On the pad, hold PS: d-pad ↑/↓ louder and quieter, ← mute. A bar at the top
of the screen shows the level. Both work while a game is in front, whatever
runs it, and the bar is drawn over the game:

- Sound: `wpctl` (PipeWire), else `pactl` (PulseAudio or pipewire-pulse).
- Keys on X11: grabbed for the whole screen.
- Keys on Wayland: the desktop portal's global shortcuts, else read from the
  keyboards in `/dev/input`, which needs read access to them (the `input`
  group, say). KDE takes the portal's keys only as suggestions: assign them
  once in System Settings → Shortcuts, under trebucket (the kiosk says so on
  stderr until then).
- The bar over a game: X11, or a Wayland compositor with the layer shell
  (KDE, sway, Hyprland and the other wlroots ones) and a build with
  LayerShellQt. GNOME has no layer shell, so there the volume changes
  without a bar over the game.

`trebucket kiosk volume up|down|mute` does the same from a script or over
ssh, and prints the level.

The settings cover the profiles (play as, add, rename, remove), the grid
(covers in a row, order, titles, games that cannot run here, clock) and
the system: reload, Bluetooth, the network, the sound output, whether games reach the network (see
[Keeping games off the network](#keeping-games-off-the-network)), a
projectile, sync the local copy. The grid settings and the favourites are kept in the config folder
as `kiosk.json`, or `kiosk.<profile>.json` per profile, so they follow a
shared one and its local copy. `trebucket help kiosk` lists the keys.

Settings → Bluetooth talks to BlueZ over the system bus (no Qt Bluetooth or
KDE library). It switches the adapter on and off, lists the devices that are
connected and paired (with their battery, when BlueZ knows it), connects,
disconnects and forgets them, and searches for new ones to pair, such as a
gamepad or a headset. Anyone at the TV may pair and forget; forgetting, and
disconnecting a gamepad (it may be the one in the hand), ask first. While
the page is open the kiosk answers BlueZ's pairing questions itself (it
shows the code to compare, or asks for a PIN on the on-screen keyboard),
for the pairings it starts only: the desktop's own Bluetooth agent keeps
the rest. A new device is trusted, so a pad comes back later at the press
of PS. A gamepad that pairs is then offered to a profile ("Whose is it?").
A headset that connects is picked in Settings → Sound output.

Settings → Sound output lists the outputs the sound server has (an
unplugged one, such as HDMI with the TV off, says so) and makes the one
picked the default, so the volume and the games' sound go there. With
"Always use the chosen output" on, the kiosk makes it the default again
whenever something else took over: when the kiosk starts, before each
game, and the moment outputs come and go (a USB device that won over HDMI
at boot because the TV was off, a headset that connected). While the chosen
output is missing, the sound stays where the sound server put it and the
choice is kept; once it is back it is the default again. The choice
belongs to the machine (`audio/sink` and `audio/forceSink` in its own
`$XDG_CONFIG_HOME/trebucket/trebucket.conf`, not in a shared config
folder). It goes through `pactl` (PulseAudio or pipewire-pulse), whose
`pactl subscribe` tells it when outputs change, else `pw-dump` and `wpctl`
(PipeWire alone), which are read on starting, before a game and on coming
back from one.

Settings → Network shows whether the internet answers and each Wi-Fi,
cable and mobile device: what it is connected to, the signal and band of a
Wi-Fi network, the speed, the addresses, the gateway, the hardware address,
and the name servers in `/etc/resolv.conf`. It asks NetworkManager when that
runs (also with iwd under it), else iwd, else reads the kernel alone
(`/sys/class/net`, `/proc/net/route`); the addresses and routes always come
from the kernel. Virtual devices (bridges, VPNs) are left out unless the
default route goes through them. iwd answers only users its D-Bus policy
lets in (a group such as `netdev` or `wheel`); the page says so when it
does not. It is read every two seconds while it shows, and not at all
otherwise.

With NetworkManager or iwd it also switches Wi-Fi on and off and lists the
networks in reach (the connected one, then the saved ones, then by signal).
Enter on one connects; on a saved or connected one it offers connect or
disconnect, a new passphrase and forget (forgetting asks first). This works
on any network, also one the kiosk did not connect, so the TV alone (a bare
window manager, no other network tool) can move to another network or take
the router's new passphrase. A hidden network is joined by its name. The
passphrase is typed first, on the on-screen keyboard (it has a layer of
symbols), and only then handed over: to NetworkManager in the connection
(kept by it, not in a desktop's wallet), to iwd when it asks the kiosk's
agent. Typing on a gamepad takes as long as it takes; the daemons never
wait on it. A passphrase that is not accepted is asked for again, the text
kept to mend; a saved one that stops working (the router changed it) is
asked for too. A new network that fails is not kept, and a saved one keeps
its old passphrase (NetworkManager has it put back; iwd cannot be told a
new one, so the network is forgotten first and saved again once it
connects). The kiosk's agent answers only for a connect it started and
only to the daemon; to NetworkManager it says "cancelled" there, so no
desktop agent is asked behind it, and the desktop keeps the rest.
Enterprise (802.1X) and WEP networks are shown but joined from the page
only once they are saved, with `nmcli` or `iwctl`.

Name servers of one's own (up to three, IPv4 or IPv6) go on the
connection the internet goes through, with NetworkManager only, and only
where it writes `/etc/resolv.conf` (not with `dns=none` or
`rc-manager=unmanaged`; the page says why). They are saved in that
connection and applied at once; "The network's own" goes back to what DHCP
announces. With iwd alone, or without either, the name servers stay as the
system has them. NetworkManager's polkit rules let the active session do
all this; iwd's D-Bus policy decides for iwd.

### Save states and pause

An emulator's save states can be used from the PS menu, and the game
paused while the menu is up. The keys are typed into the game as a player
would, through a keyboard of the kiosk's own on `/dev/uinput` (the gamepad
rule's access). They are set on the version, or once in the `lib.json` of
a shared library the emulator's versions take (the version's own fields
win, per field):

```json
"saveStates": {
    "slots": 10,
    "save": ["shift+f{n}"],
    "load": ["f{n}"],
    "files": "sstates/*.{n:02}.p2s",
    "thumbnail": "zip:Screenshot.png"
},
"pauseKeys": ["space"]
```

- `save` and `load` are key combinations typed in turn (the names of
  `trebucket pad keys`): `{n}` is the slot from 1, `{i}` from 0. Instead of
  a template they can be one list per slot. For an emulator that only has
  "next slot" and "previous slot" keys, `select` (`{"next": "f2",
  "previous": "shift+f2", "start": 1}`) moves the emulator's slot first,
  counted from `start` at launch, and `save` and `load` then act on the
  current slot.
- `files` is where the states are, a glob in the game's tree (the work
  dir in archive and layers mode) matched without case. `{n:02}` pads the
  slot to two digits. With it, the slot list shows when each slot was
  saved ("Today 14:05", "22 Nov"), loading offers only the used slots, and
  saving over one asks first. After a save the kiosk waits for the slot's
  file to change, then says "Saved to slot 3" over the game, or that the
  save failed. `thumbnail` is the picture of a state: an entry of the
  state when that is a zip (`zip:Screenshot.png`), or a file beside it
  (`sidecar:.png`).
- `pauseKeys` are typed when PS opens the menu over the game, and again on
  going back to it: a toggle, so the kiosk keeps count and never types it
  "just in case". Loading and saving go back to the game unpaused, first
  unpausing it unless `"whilePaused": true` says the emulator takes the
  keys while paused. `"pause": "focus"` is for an emulator that pauses
  itself when it loses the focus: nothing is typed.
- `"saveStates": false` or `"pauseKeys": []` on a version turns off what
  its library has.

## Gamepad mapping

A game that only knows keyboard and mouse can be played with a pad. Give
it a `gamepad` object in its `trebucket.json`:

```json
"gamepad": {
  "buttons": {"south": "enter", "east": "esc", "west": {"key": "space", "turbo": 8},
              "l1": {"layer": "menu"}, "r2": "mouse_left", "l2": "mouse_right"},
  "dpad": "arrows",
  "leftStick": "wasd",
  "rightStick": {"mode": "mouse", "speed": 900},
  "layers": {"menu": {"buttons": {"south": "f5", "east": "f9", "north": "ctrl+s"}}}
}
```

- Buttons are named by position (`south` is Cross on a PlayStation pad and
  A on an Xbox one). An action is a key or combination, a mouse button, a
  wheel step, or an object with `turbo` (presses per second while held),
  `toggle` (one press holds the key down until the next press) or `layer`
  (while that button is held, the named layer is on top). `{"disc":
  "next"}` changes the disc of the running game (see
  [Changing the disc](#changing-the-disc)).
- A stick moves the mouse, scrolls, or presses keys (`arrows`, `wasd`, or
  a key per direction), with its own speed, dead zone and threshold.
- It builds up in levels: the runner's default in the config folder's
  `gamepad.json` (`{"runners": {"wine": {...}}}`), then the `gamepad` of
  each shared library the version takes (its `lib.json`, in layer order),
  then the game's `gamepad`, then the version's. Each level changes only
  the buttons, stick fields and layers it names. A runner default applies
  only to games that have a `gamepad` value (`{}` is enough); a library's
  applies to every version that takes it, so an emulator's map is written
  once. A version turns mapping off with `"gamepad": false`.
- It works whichever runner starts the game and wherever the launch comes
  from (window, kiosk, command line, `serve`). The session starts a helper
  (`trebucket __padmap`) next to the game. The helper reads the pad with
  SDL3 and types through a virtual keyboard and mouse on `/dev/uinput`.
  It stops with the game, and the kiosk pauses it while the kiosk itself
  is in front.
- The real pad is hidden from the game, so a game that reads pads doesn't
  act twice. The helper grabs the pad's evdev devices, SDL games are kept
  off hidraw, and Wine's HID bus is turned off (`winebus.sys=d`).
  `"passthrough": true` lets the game see the pad as well.

Edit it in the game's edit dialog (Gamepad tab: the game and each
version, with a pad button selecting its row and a key recorder), the
runner defaults in Settings → Gamepad, or by hand. `trebucket pad show
GAME` prints what each version ends up with, `trebucket pad test GAME`
shows what it would type without sending anything, `trebucket pad keys`
lists the names, and `verify` checks the mappings.


## Playing together

A game says in its `trebucket.json` what it can do:

```json
"isMultiplayer": "split",
"maxPlayers": 2,
"player1Mapping": {"buttons": {"south": "ctrl"}, "dpad": "arrows"},
"player2Mapping": {"virtualPad": true}
```

- `false` (or nothing): one player. Every pad plays, as the profile in use;
  grab another when the battery runs out.
- `"hotSeat"`: turns on the same buttons. Played the same way for now.
- `"split"`: each player has their own input. `playerNMapping` goes on top of
  the `gamepad` levels: keys and mouse, shared by all the players, or
  `"virtualPad": true`, a pad of their own that the game sees and that stays
  when the real one behind it changes.

The kiosk and the window ask who plays a split game before it starts, and
`trebucket launch --players a,b` says so on the command line. In the kiosk
each pad joins with ✕, picks a profile with ←→, Options starts and □ is
"I'm playing alone", which plays the game like `false`. Whose pad is whose is
kept (`trebucket pad assign`, or Settings → Gamepads). In the game, PS on the
pad in your hand offers to use it for any player. PS again closes the menu.

Saves, play time and the lock stay with the profile in use, whoever joins.

A guest needs no account: a Local profile (`trebucket profile add --local`, or
add one in the dialog) has no password and reaches nothing remote: no sign-in
over HTTP or MCP, no remote library.

## Projectiles

A projectile is a zip that builds a game folder: a small script, and the files
that may be shared, like patches and notes. It holds no copyrighted game data.
You bring your own copy, and the script fetches the rest from where its
authors publish it, with each file checked against a known hash.

```
projectile(1, "mygame-port", "1.0");
workdir("my-game");

Gog = fask("Path to your GOG offline installer");
if (!verify(Gog, "sha256:aa…")) {
    stop("This projectile needs the GOG installer.");
}
unpack(Gog, "originals/");
pack("originals/", "mygame-gog.7z", "max");
frdr("originals/");

json['id'] = "mygame";
json['title'] = "My Game";
json['versions'][1] {
    ['id'] = "gog";
    ['runner'] = "wine";
    ['executable'] = "GAME.exe";
    ['source']['type'] = "layers";
    ['source']['layers'][1]['path'] = "mygame-gog.7z";
}
build_config();
```

The language has no loops, no user functions, and no way to start a program,
and a script can only touch its own folder. That limits what a script does
while it runs, and nothing more: the game it builds runs on your CPU.

Software, even free software, may be careless or hostile. Inspect what you
download, projectiles included, or at least get it from well-recommended,
trusted creators. trebucket tries to protect you where it can, but it cannot
guarantee it.

```sh
trebucket projectile inspect mygame.projectile           # the script, every URL and hash
trebucket projectile apply mygame.projectile --fetch     # downloads only with --fetch
```

The window has a Projectile button and the kiosk a row in its settings. Both
show the same summary first, then a terminal box with the progress, and ask
Y/N and file questions in dialogs. `build_config()` shows what the game will
run and asks once more, then writes its `trebucket.json` and adds it to the
library. A script without it just builds the folder.

A script asks for a CD with `fdsc("Insert CD 1", "iso,cue")`. Answer with an
image you already have, or with the drive the disc is in, and it is ripped
into the game folder, named after its label. A disc with only a data track
becomes a `.iso`; one with audio tracks a `.cue` and `.bin` read raw by
`cdrdao`. When `whipper` is set up for the drive (`whipper offset find`),
it reads the audio a second time with the drive's read offset corrected,
checked against AccurateRip, and its tracks go into the `.bin`. whipper
looks the disc up on MusicBrainz, and the prompt says so. Each rip is checked
against the drive's table of contents before it is kept. While they read,
the run shows their progress, read errors and each track's check, also
when the output goes to a file, and checks read errors against the disc's
files. A SafeDisc disc rips with its files whole but not redump-exact; the
drive is told not to retry its deliberately broken sectors.

```sh
trebucket projectile apply mygame-cd.projectile --file "Insert CD 2=/dev/sr0"
```

## Shared libraries

Some files many games want: a DirectDraw wrapper such as cnc-ddraw, a Glide
emulator, a runtime. A shared library keeps them once, in the config folder
under `libs/<name>/<version>/`, and a version takes one as a layer, after the
game's own so that its files win:

```json
"source": {"type": "layers", "layers": [
    {"path": "game.7z"},
    {"lib": "cnc-ddraw"},
    {"path": "ddraw-settings"}
]}
```

Without `"version"` the layer takes the newest one installed; projectiles pin
it. A library may bring DLL overrides (`ddraw=n,b`; the version's own win)
and registry files, imported into the prefix before the version's own.

Projectiles install libraries with `flib()`, which always asks first and
shows every file with its hash, every override and every registry line. A
projectile that installs only a library needs no game folder. trebucket
comes with one for cnc-ddraw:

```sh
trebucket projectile apply cnc-ddraw --fetch   # asks before installing
trebucket lib                                  # what is installed, and what uses it
trebucket lib show cnc-ddraw                   # files, overrides, registry, provenance
trebucket lib remove cnc-ddraw 7.1.0.0 --yes   # refused while games take it, unless --force
```

The window lists them under Settings, Libraries. Remote clients and the
offline copy get each game's libraries along with it.

## Using it from Claude Code (MCP)

trebucket includes a Model Context Protocol server. The tools run the CLI
with `--json`, so they see the same library that you do.

```sh
claude mcp add trebucket -- trebucket mcp            # stdio
claude mcp add trebucket -- ssh gamebox trebucket mcp # on another machine
```

Or over HTTP, from `trebucket serve` (below): turn HTTP on under
Settings → Server, and copy the `claude mcp add` command with the key from
that page.

## Running in the background: `trebucket serve`

`trebucket serve` is the launcher without a window, one per user and
machine. In a desktop session it takes over the launches from the command
line (otherwise the open window or kiosk does), keeps the local copy of a
shared config folder in sync, and can serve HTTP. On a machine without a
desktop, such as a NAS with a build made with `-DTREBUCKET_GUI=OFF
-DTREBUCKET_KIOSK=OFF`, it is the library server.

```sh
trebucket serve start               # in the background; `serve stop` stops it
trebucket serve autostart on        # XDG autostart: starts when you log in
trebucket serve set http on         # API and MCP on 127.0.0.1:7480
trebucket serve set listen 0.0.0.0:7480
trebucket serve key --new           # the admin key (MCP, everything)
trebucket serve status
```

Its settings belong to the machine (they stay in
`~/.config/trebucket/trebucket.conf` even with the config folder on a
share) and a running daemon applies them at once; the window's
Settings → Server shows the same. Over HTTP, profiles sign in with their
name and password (`trebucket profile passwd`), and the admin key opens
everything. The HTTP is plain and meant for the LAN: see
[Keep it on the LAN](#keep-it-on-the-lan). `dist/` has an OpenRC script
and a systemd user unit for running it as a service. `trebucket help serve`
lists the API.

### Keep it on the LAN

`serve` is a library server for home: the NAS hands its games to the
machines in the house. Its HTTP is plain, and trebucket will not encrypt
it; nothing it sends between your own machines needs to be secret.

Don't put it on the internet. A reverse proxy (Caddy, nginx) can add HTTPS
and make it reachable from outside, but that is not a setup trebucket
recommends or supports. trebucket is a launcher, and running programs is
what it is for: whoever has a profile's password or a key can run code on
the server as trebucket's user, and from there root on that machine is a
technicality. To play away from home, come in over a VPN to your LAN
instead.

Two settings help on the LAN too:

```sh
trebucket serve set token-days 30          # sign-ins expire after a month
trebucket config code-execution forbid --yes
```

With code execution forbidden, trebucket starts nothing on this machine:
no game, runner, hook or external tool, from the window, the kiosk, the
command line or the network. It serves game packages and keeps saves and
stats, and over MCP only what reads is left. This suits a NAS that only
hands out games. A stolen key or password then gives away what trebucket
holds (the game list, the games, the stats) rather than a way to run
programs, as long as the switch holds. It is one more wall, not a reason
to open the server to the internet: don't rely on it alone.

`trebucket serve set trusted-proxies ADDR` names a reverse proxy whose
`X-Forwarded-For` header gives the real client, for the sign-in limits and
the access log.

The switch goes one way. The window, the kiosk, the command line and MCP
can all forbid; none of them can allow again. That takes editing
`codeExecution` in `~/.config/trebucket/trebucket.conf` by hand. A value
that is not `allow` counts as forbid, as does a file that cannot be read.

## Playing from another machine: `trebucket remote`

A machine can play the games of another one's `serve` without sharing a
folder: the server hands out the trebucket.json, the cover and the files a
version builds from.

```sh
trebucket remote url http://nas:7480     # once per machine
trebucket remote login                   # the profile's password, on stdin
trebucket remote list                    # the server's games
trebucket remote add mygame                 # into this machine's library
trebucket launch mygame                     # downloads at the first launch
trebucket launch mygame --update            # fetch the server's changes first
```

Each local profile signs in to its own profile on the server (by default
the one with the same id); without profiles the machine has one sign-in.
The sign-ins stay in `~/.config/trebucket/remote.json`, never in a shared
config folder. A remote archive-mode version always keeps its build, and
its saves are synced with the server before and after each session, file by
file; a file changed on both sides takes the server's copy and keeps this
machine's in `.trebucket-remote/conflicts/`. A folder-mode game is a plain
copy, played in place, without save sync. When the server cannot be
reached, the game still starts from what is here; saves and play time wait
and go with the next session or `remote sync`. The window asks before
playing when the server has an update; `launch` says so and plays what is
here. Settings → Remote has the same switches: whether saves are synced,
whether downloaded sources are kept once built, and where remote games go.

## Home Assistant

`custom_components/trebucket` in this repository is a Home Assistant
integration (install it through HACS as a custom repository, or copy the
folder into Home Assistant's `custom_components`). It talks to `serve` on
the machine the games run on, over the same plain HTTP, so the same rule
holds: [keep it on the LAN](#keep-it-on-the-lan).

On the game machine:

```sh
trebucket serve set http on
trebucket serve set listen 0.0.0.0:7480   # or the machine's LAN address
trebucket serve key --ha --new            # the Home Assistant key (tbh_…)
trebucket serve start
```

With `avahi-publish-service` installed (avahi's utilities), `serve`
announces itself on the LAN (`_trebucket._tcp`) while it listens beyond
this machine, and Home Assistant offers to add it; otherwise add it by hand
with the address and port. Either way it asks for the key.

The Home Assistant key reaches less than the serve key: the library (with
this machine's remote games too, since they launch here), the sessions,
covers and `/api/v1/control`, nothing else; no MCP, no edits.
`trebucket serve key --ha` shows it, `--ha --new` replaces it and
`--ha --delete` drops it.

What Home Assistant can do depends on what is open on that machine:

- `serve` alone: the library, the games running and the play time.
- With a front end, the kiosk or the window (whichever holds the front
  socket first): launch a game (as the front end's current profile, or
  another one with the `trebucket.launch` service), stop it, pause it
  (through the game's `pauseKeys`; a game without them cannot pause),
  change its disc, press buttons, set the volume and the sound output,
  pick the profile, and suspend, reboot or power off the machine. Power is
  refused while a game runs or starts.

The buttons (the remote entity's `send_command`: `up`, `down`, `left`,
`right`, `enter`, `back`, `menu`, `view`, `home`, `prev`, `next`, `x`,
`y`) go to whatever is in front: the kiosk's menus, or the game, typed
through uinput (the same way `quitKeys` are). A launch from Home Assistant
starts the game on this machine, so a Local profile can launch too; with
code execution forbidden, nothing launches.

The entities: a media player (the game in front, its cover, the library as
sources, stop, pause and volume), a remote, sensors (the game, the games
running, what is starting and how far, play time per profile, gamepad
batteries), selects (profile, sound output), buttons (suspend, reboot,
power off, stop the game, next disc) and binary sensors (a front end open,
playing). A game's end fires the `trebucket_game_ended` event, with the
session report; a disc change fires `trebucket_disc`.

**Browse media** on the media player (or the Media panel) shows the
library as covers, in folders: recently played, favourites, all games, and
by genre and platform. Picking a game launches it.

Under it is the control API, open to the Home Assistant key, the serve key
and admin profiles:

- `GET /api/v1/control/state`: the front end's state (`null` without one),
  the sessions, whether code may run.
- `GET /api/v1/control/events?after=SEQ&wait=SECONDS`: a long poll (up to
  25 s) for what happened after `SEQ`; without `after`, or with one too
  old, it answers at once with `reset: true` and the whole state.
- `GET /api/v1/control/stats?profile=ID`: play time and the last game.
- `POST /api/v1/control/CMD` with a JSON object: `launch` (`game`,
  `version`, `profile`, `update`), `stop`, `pause` (`paused`), `key`
  (`key`), `volume` (`level`, `step`, `muted`), `output` (`name`), `power`
  (`action`: `suspend`, `reboot`, `poweroff`), `profile` (`profile`),
  `disc` (`target`: `next`, `previous`, `eject` or a number; `drive`).
  Without a front end they answer 409 `no_frontend`.
