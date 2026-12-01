# trebucket

A game launcher for Linux that keeps each game packed in an archive, in
the state it was in just after it was installed, and builds a playable copy
from that archive when you launch.

Most launchers run games from an installed folder, and that folder drifts:
patches, mods, settings and saves pile up among the game's own files until
nobody knows what a clean copy looked like. trebucket installs a game once
and packs the result (a projectile can do this from a store installer or a
CD). Disc images that a game reads directly are kept as they are. Each
version of a game is a recipe: this archive, then that fan patch, then this
source port binary. At launch the stack is unpacked into a work dir and the
game runs there. Whatever the game writes (saves, settings, high scores) is
kept apart, in the game's data dir. The archives never change and their
checksums are pinned, so a clean game is always one step away.

It is meant for people who care about what is actually being run: people
who preserve games, modders, players of old PC games, bug reporters who need
a vanilla build to compare against, and anyone who wants their library to
still work in 20 years.

## What it does

- **Layers and patches.** A version is a stack of archives and folders laid
  over each other, with text and binary patches (unified diff, BPS,
  RTPatch) applied on top. The same archives give "vanilla", "patched" and
  "source port" versions side by side, each with its own saves or sharing
  them.
- **Kept builds.** A big game need not be unpacked at every launch: with
  `keepBuild` the work dir is kept and rebuilt only when a layer or patch
  changes. Old builds expire after a time you choose.
- **Checksums.** `trebucket verify --store` pins every layer by sha256 and by
  a content hash that survives a repack.
- **Wine without the fuss.** One prefix per game or version, drive letters,
  registry files, DLL overrides and save folders, all written in the game's
  `trebucket.json`. Disc images are mounted as real CD-ROM drives, with the
  disc's label and serial number, and its CD audio tracks play.
- **Shared libraries.** Files many games want (a DirectDraw wrapper, a Glide
  emulator, an emulator's settings) are installed once and taken by a
  version as a layer.
- **Profiles.** Each person has their own saves, play time and gamepad.
- **Projectiles.** A small, checked script that builds a game folder from
  your own copy and the free patches and ports it needs, asking before it
  downloads or installs anything.
- **A desktop window, a TV front end and a command line.** The window (Qt
  Widgets) is a sortable table with covers, screenshots and manuals. The
  kiosk is a full-screen front end for a TV, driven by a gamepad, with
  Bluetooth, Wi-Fi, sound output, volume and save states from the PS
  button. Every command takes `--json`, and an MCP server lets AI assistants
  manage the library.
- **Gamepad mapping.** A gamepad can be mapped to keyboard and mouse for
  games that never knew one, per game, per version or per emulator.
- **A server at home.** `trebucket serve` on a NAS hands its games to other
  machines. `trebucket remote` adds them, downloads what a version needs at
  its first launch, and syncs each profile's saves with the server.
- **Games kept off the network**, per game, in a network namespace of their
  own.
- **Home Assistant.** An integration (in `custom_components/`, for HACS)
  shows the library, what is playing and the play time, and through the
  kiosk or the window launches, stops and pauses games, presses buttons
  and sets the volume.

Each game folder holds its own `trebucket.json`, so a folder can be copied
to another machine and added there. What belongs to the machine (where Wine
is, the server's settings) stays in `~/.config/trebucket/trebucket.conf`.

## Building

You need:

- CMake ≥ 3.21 and a C++20 compiler
- Qt ≥ 6.4: Core and Network; Gui and Widgets for the window; Gui, Qml,
  Quick and DBus for the kiosk; Test for the tests; Qt PDF (optional) for
  PDF manuals in the kiosk
- libarchive, xxHash and zlib
- SDL3 ≥ 3.2, for gamepads
- the mingw-w64 cross compiler for i686 (`i686-w64-mingw32-gcc`, and
  `x86_64-w64-mingw32-gcc` if you have it), for the CD audio driver and disc
  changer that run inside Wine
- optional, for the kiosk's volume bar over a game: libX11 with X11-xcb
  (X11), and LayerShellQt ≥ 6.6 with wayland-client (Wayland)

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
(cd build && QT_QPA_PLATFORM=offscreen ctest)   # optional; also runs the Wine parts when wine is on the PATH
```

Each part can be left out, and what it needs with it:

| Option | Leaves out |
|---|---|
| `-DTREBUCKET_GUI=OFF` | the desktop window (Qt Widgets) |
| `-DTREBUCKET_KIOSK=OFF` | `trebucket kiosk` (Qt Quick, QtDBus) |
| `-DTREBUCKET_SDL=OFF` | gamepads and gamepad mapping (SDL3) |
| `-DTREBUCKET_PDF=OFF` | PDF manuals in the kiosk (also left out when Qt PDF is missing) |
| `-DTREBUCKET_MCP=OFF` | the MCP server |
| `-DTREBUCKET_CDAUDIO=OFF` | the Wine CD audio driver and disc changer (no mingw-w64 needed; images still mount, without music) |
| `-DTREBUCKET_HARDEN=OFF` | stack protector, FORTIFY, libstdc++ assertions and full RELRO (for an ASan build) |
| `-DTREBUCKET_TESTS=OFF` | the tests |

All are on by default. A library server without a desktop needs only Qt
Core and Network: `-DTREBUCKET_GUI=OFF -DTREBUCKET_KIOSK=OFF
-DTREBUCKET_SDL=OFF`.

## Installing

For yourself:

```sh
cmake --install build --prefix ~/.local     # ~/.local/bin/trebucket
```

or for the whole system:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j
sudo cmake --install build
```

This installs `bin/trebucket` and, under `share/trebucket/`, the Wine
helpers, the projectiles that come with trebucket, the udev rule and its
installer, and the service files for `trebucket serve`. Run `trebucket`
with no arguments for the window, `trebucket kiosk` for the TV front end,
or `trebucket help` for the command line.

At run time, depending on what you play:

- **Wine**, for Windows games. Point trebucket at it unless `wine` is on the
  PATH: `trebucket config runner wine /opt/wine/bin/wine`.
- **DOSBox-X** or an emulator, run like any other program.
- **innoextract**, for projectiles that unpack Inno Setup installers.
- **cdrdao**, and optionally **whipper**, for ripping discs in projectiles.
- **PipeWire** (`wpctl`) or **PulseAudio** (`pactl`), for the kiosk's volume
  and sound output; **BlueZ**, and **NetworkManager** or **iwd**, for its
  Bluetooth and network pages; **logind** or **elogind**, for sleep and
  power off.
- Unprivileged user namespaces in the kernel, for keeping games off the
  network.

### Gamepads (udev rule)

The kiosk reads gamepads with SDL. A DualShock 4 or DualSense also needs
its hidraw node, for the PS button, lightbar and rumble. Gamepad mapping,
save states and quit keys type into games through `/dev/uinput`, which
needs `CONFIG_INPUT_UINPUT` in the kernel. The udev rule gives both to the
person at the seat. Install it once, as root:

```sh
sudo ~/.local/share/trebucket/udev/install-gamepad-rules.sh
# or from the source tree:  sudo dist/udev/install-gamepad-rules.sh
```

The rule uses `TAG+="uaccess"`, which needs logind or elogind. On a machine
without a seat manager (a TV box that logs a user straight into X), give the
nodes to a group and put the kiosk's user in it:

```sh
sudo dist/udev/install-gamepad-rules.sh --group input
sudo usermod -aG input <kiosk user>
```

`--remove` takes the rule out again. In the `input` group the kiosk can also
read the keyboards' volume keys on Wayland when the desktop has no global
shortcuts portal.

### The DirectDraw wrapper (cnc-ddraw)

Many old Windows games draw with DirectDraw, which runs badly under Wine,
full screen especially. trebucket comes with a projectile that installs
[cnc-ddraw](https://github.com/FunkyFr3sh/cnc-ddraw) as a shared library.
It downloads the release from GitHub, checks its hash, and shows every file
and DLL override before it asks to install:

```sh
trebucket projectile apply cnc-ddraw --fetch
trebucket lib show cnc-ddraw
```

A version then takes it as a layer after the game's own files, with a
`ddraw.ini` of its own in a later layer if the defaults don't suit:

```json
"source": {"type": "layers", "layers": [
    {"path": "game.7z"},
    {"lib": "cnc-ddraw"},
    {"path": "ddraw-settings"}
]}
```

The window has the same under Settings → Libraries.

### Running in the background: `trebucket serve`

`trebucket serve` is trebucket without a window. In a desktop session it
takes the launches from the command line and keeps the local copy of a
shared config folder in sync. On a machine without a desktop it is the
library server for `trebucket remote`. Its HTTP API and MCP server stay off
until you turn them on.

In a desktop session, start it when you log in:

```sh
trebucket serve autostart on      # an XDG autostart entry
```

As a systemd user service:

```sh
mkdir -p ~/.config/systemd/user
cp build/trebucket-serve.service ~/.config/systemd/user/   # a /usr install puts it in /usr/lib/systemd/user
systemctl --user enable --now trebucket-serve
loginctl enable-linger $USER      # only without a desktop: runs it without a login
```

As an OpenRC system service, for a NAS or a TV box:

```sh
sudo cp ~/.local/share/trebucket/openrc/trebucket-serve.initd /etc/init.d/trebucket-serve
sudo cp ~/.local/share/trebucket/openrc/trebucket-serve.confd /etc/conf.d/trebucket-serve
sudoedit /etc/conf.d/trebucket-serve    # TREBUCKET_USER, and TREBUCKET_BINARY if not /usr/bin/trebucket
sudo rc-update add trebucket-serve default
sudo rc-service trebucket-serve start
```

Then, as that user:

```sh
trebucket serve set http on                # API and MCP on 127.0.0.1:7480
trebucket serve set listen 0.0.0.0:7480    # for the other machines on the LAN
trebucket serve key --new                  # the admin key
trebucket profile passwd <profile>         # profiles sign in with a password
trebucket serve status
```

**Keep it on your LAN.** `serve` is a library server for the machines at
home, and its HTTP is plain on purpose: trebucket does no encryption. Don't
put it on the internet, not even behind a reverse proxy that adds HTTPS. A
launcher's job is to run programs, so a stolen profile password or key
means code running on the server, and root on that machine is not far
behind. `trebucket config code-execution forbid --yes` makes a machine
start nothing at all, which narrows what a stolen password gives away, but
don't let it be the only thing between the server and the internet. To
play away from home, reach your LAN over a VPN. The
[guide](docs/guide.md#keep-it-on-the-lan) has more.

### Home Assistant

Add this repository to HACS as a custom repository (type: integration), or
copy `custom_components/trebucket` into Home Assistant's
`custom_components`. On the game machine, turn on HTTP on the LAN as above
and make a key for it:

```sh
trebucket serve key --ha --new   # reaches the library and the controls only
```

Home Assistant finds the machine by itself when `avahi-publish-service` is
installed there; otherwise add trebucket under Settings → Devices &
services with its address. The [guide](docs/guide.md#home-assistant) lists
what it can do.

### The kiosk on a TV

`trebucket kiosk` runs full screen in any X11 or Wayland session. To make a
machine a games console, log a user in automatically and start the kiosk
from the session's autostart, for example with
`~/.config/autostart/trebucket-kiosk.desktop`:

```ini
[Desktop Entry]
Type=Application
Name=trebucket kiosk
Exec=trebucket kiosk
```

A bare window manager can start it from its own start-up file or from
`~/.xinitrc`. On a box without a keyboard, start it in a loop, so it comes
back if it is quit. `trebucket help kiosk` lists its keys and buttons.

### From an AI assistant (MCP)

```sh
claude mcp add trebucket -- trebucket mcp              # stdio, this machine
claude mcp add trebucket -- ssh gamebox trebucket mcp  # another machine
```

Or over HTTP from `trebucket serve`: the window's Settings → Server shows
the `claude mcp add` command with the key.

## A first game

```sh
mkdir -p ~/games/mygame && cp mygame-setup.7z ~/games/mygame/
trebucket new ~/games/mygame --title "My Game" --template wine \
    --source mygame-setup.7z --executable GAME.EXE
trebucket validate my-game
trebucket verify my-game --store
trebucket launch my-game
```

The [guide](docs/guide.md#quick-start) takes it further: a second, patched
version built from layers, where the saves go, and going back to a clean
game.

## Documentation

- [Guide](docs/guide.md): how a game runs, discs, profiles, the kiosk,
  gamepads, projectiles, libraries, the server and remote play.
- [trebucket.json reference](docs/trebucket-json.md): every key, generated
  from the JSON Schema (`trebucket schema`).
- [Command line](docs/cli.md): every command and its `--json` output,
  generated from `trebucket help`.
- [Projectile scripts](docs/projectile-syntax.md): the language of
  projectiles.

## Licence

trebucket is free software under the [European Union Public Licence v1.2](LICENSE)
(EUPL-1.2).
