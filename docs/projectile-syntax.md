<!-- SPDX-License-Identifier: EUPL-1.2 -->
# Projectile script: syntax specification

**Status: language version 1, implemented, except where section 13 says
"not yet".**

A projectile builds a game folder. It holds what may be shared (patches, freely redistributable parts) and a script that
gets the rest. It holds no copyrighted game data: you bring your own copy.

## 1. Trust

Software, even free software, may be careless or hostile, and it runs on
your CPU. Inspect what you download, projectiles included, or at least get
it from well-recommended, trusted creators. trebucket tries to protect you
where it can, but it cannot guarantee it.

This language limits what a script can do while it runs. It says nothing
about the game it builds, which runs on your machine when you launch it.

## 2. Package

A projectile is a zip named `<name>.projectile`:

```
mygame-port.projectile
  projectile.txt      the script (required, at the root)
  patches/...         anything else is a bundled file
```

`projectile.txt` is UTF-8 with LF or CRLF line ends and no BOM. Characters a
viewer would show as something else are refused anywhere in it, comments
included: control characters, and the ones that reorder text. The zip goes
through the same archive safety checks as any other archive.

**A bundle** can sit next to it: a second zip with the same name and the
extension `.bundle`, so `mygame.projectile` goes with `mygame.bundle`. It holds
extras that may be shared freely and that the script would otherwise
download: patches, mods, fan translations. A projectile still works without
one, and a bundle keeps working after the site it came from is gone. Only
files that are free to redistribute belong in it.

The script pins the bundles it trusts by hash, with `bundle("sha256:...")`
lines in the header. A bundle file next to the projectile is used only when
its sha256 is one of those. Any other bundle is left out whole, and the run
says so once. A bundle goes through the same archive checks as the package.

**Named bundles** sit beside the main one: `mygame-gray.bundle` for the name
`gray`, pinned with `bundle("gray", "sha256:...")`. They hold what should
stay apart from the main bundle, so it can be left out or shared on its own:
material whose redistribution is unclear, say. Only `fbnd(path, "gray")`
reads one; `fget` never looks in a named bundle. Each has its own variable,
`_BUNDLE_GRAY`.

## 3. Example

```
# My Game: a source port over your GOG copy
projectile(1, "mygame-port", "1.0");
workdir("my-game");

GogHash  = "sha256:aa…";
PortHash = "sha256:cc…";
FpHash   = "sha256:dd…";
FpName   = "MyGame.Patch.v2.5.exe";

Gog = fask("Path to your GOG offline installer of My Game");
if (!verify(Gog, GogHash)) {
    stop("This projectile needs the GOG installer.");
}
unpack(Gog, "originals/");

fint("mygame-windowed.diff");
pack("originals/", "mygame-gog.7z", "max");
frdr("originals/");

Port = fget("someone/openport openport-*-linux.tar.xz", "github_release");
if (verify(Port, PortHash)) {
    unpack(Port, "openport/");
}

applyPatch = ask("Do you want the fan patch to be applied?");
if (applyPatch) {
    Fix = fget("https://example.org/" . FpName, "url") ?: fget("mygame-patch-25/" . FpName, "ia");
    if (verify(Fix, FpHash)) {
        unpack(Fix, "fanpatch/", "*.dll *.exe");
    }
}

manualAvailable = fget("https://example.org/mygame/Manual.pdf", "url");
if (manualAvailable !== false) {
    fmov("Manual.pdf", "Docs/Manual-en.pdf");
}

fput("Bundled, patched, and made playable by <nickname>", "credits.txt");
echo("Done. Have fun.");
```

## 4. Lexical rules

- **Comments:** `#` to the end of the line.
- **Names:** `[A-Za-z_][A-Za-z0-9_]*`, case-sensitive, with no `$`.
- **Reserved words:** `if`, `else`, `true`, `false`, `CI` (see
  [Paths](#9-paths)). Built-in function names, `_BUNDLE` and
  every `_BUNDLE_...` name ([Variables](#8-variables)) cannot be assigned to.
- **Strings:** double quotes only, on one line. The escapes are `\"`, `\\`,
  `\n`, `\r`, `\t` and `\xHH`; any other backslash is an error. Nothing is
  substituted inside a string, so a string always means what it shows. Single
  quotes work only for a key inside `[ ]`.
- **Numbers:** the language version in the header, a number in `[ ]`, and the
  right side of a `json` assignment, where `1999`, `-1` and `0.25` are all
  fine. The language has no number type: a variable cannot hold one.
- **Whitespace** separates tokens and otherwise means nothing.

## 5. Grammar

```
file       = header { workdir | bundle } { statement } EOF
header     = "projectile" "(" INTEGER "," STRING "," STRING ")" ";"
workdir    = "workdir" "(" STRING ")" ";"
bundle     = "bundle" "(" [ STRING "," ] STRING ")" ";"

statement  = NAME "=" expr ";"
           | NAME ".=" expr ";"
           | call ";"
           | json
           | if
if         = "if" "(" expr ")" block [ "else" ( block | if ) ]
block      = "{" { statement } "}"

json       = "json" keys "=" value ";"
           | "json" prefix "{" { keys "=" value ";" } "}"
keys       = step { step } [ "[" "]" ]
prefix     = step { step }
step       = "[" ( KEY | NUMBER ) "]"
value      = NUMBER | expr

expr       = elvis
elvis      = or { "?:" or }
or         = and { "||" and }
and        = equality { "&&" equality }
equality   = concat [ ( "==" | "!=" | "===" | "!==" ) concat ]
concat     = unary { "." unary }
unary      = { "!" } primary
primary    = STRING | "true" | "false" | NAME | call | "(" expr ")"
call       = NAME "(" [ expr { "," expr } ] ")"
```

- `projectile(language, name, version)` must come first. `workdir(name)`
  (at most once) and `bundle("sha256:...")` (any number up to the limit)
  follow it in any order, before the first statement. All take plain
  literals. A `language` newer than the build understands is refused.
- A bundle pin is `sha256:` and 64 lowercase hex digits, each pin once. A
  named pin puts the name first: 1 to 32 lowercase letters and digits. One
  name may have several pins; the limit counts them all.
- Braces are always required, even around one statement.
- Assignment is a statement, not an expression. `if (a = b)` is a parse error
  that suggests `==`.
- Comparisons do not chain: `a == b == c` is a parse error, as in PHP.

## 6. Values and operators

There are two types: **string** (raw bytes) and **bool**. Strings are bytes,
not Unicode text, so `\xHH` lets `fput` write a CP1251 file.

`false` and `""` are false. Every other string is true, including `"0"`.

| Operator | Meaning |
|---|---|
| `!a` | not, as a bool |
| `a . b` | join; `true` becomes `"1"` and `false` becomes `""` |
| `a == b`, `a != b` | loose: with a bool on either side, compare true/false; else compare bytes |
| `a === b`, `a !== b` | strict: the same type and the same value |
| `a && b`, `a \|\| b` | and, or; the result is a bool; the right side runs only if needed |
| `a ?: b` | `a` if it is true, else `b`; `b` runs only if needed |

Precedence, highest first: `!`, `.`, the comparisons, `&&`, `||`, `?:`.
Evaluation runs left to right. `?:` makes mirrors a one-liner:

```
File = fget(A, "url") ?: fget(B, "url") ?: fget(C, "ia");
```

| With `Var = ""` | Result |
|---|---|
| `Var == false` | true |
| `Var === false` | false |
| `Var == ""` | true |
| `Var === ""` | true |

## 7. Differences from PHP

| | PHP | Here |
|---|---|---|
| Variables | `$name` | `name` |
| `"0"` | false | true |
| `"1e3" == "1000"` | true (numeric strings) | false: strings compare as bytes |
| `if (x) y();` | allowed | braces required |
| `if ($a = b)` | assigns | parse error |
| `and`, `or` | operators | not in the language |
| `<?php` | required | not used |
| Argument order | varies by function (`file_put_contents(path, text)`, `copy(from, to)`) | always source, then destination |

The language has no numbers, arrays, loops, user functions, includes, or
access to the environment, the clock or external programs. Without loops
each statement runs at most once, so every script ends.

## 8. Variables

A variable exists once a statement earlier in the file assigns it. Reading a
name that nothing assigned earlier is an error found before the script runs,
which catches typos. A variable assigned only in a branch that was not taken
reads as `false`.

A **constant** is a variable assigned exactly once, at the top level, with
`=`, from string literals, other constants and `.`. Constants are worked out
before the script runs, which is what lets the preview list every URL and
hash (section 11). Where an argument "must be a constant", a literal, a
constant, or a `.` join of those will do.

**`_BUNDLE`** is set by the run, not the script: `true` when a bundle the
script pins is next to the projectile, `false` otherwise. The script cannot
assign it. Reading it in a script that pins no bundle is an error before the
run, because it could only ever be `false`.

**`_BUNDLE_<NAME>`** is the same for a named bundle, the name in capitals:
`_BUNDLE_GRAY` for `bundle("gray", ...)`. Reading one whose name the script
does not pin is an error.

## 9. Paths

Every path in a script is relative to the working folder. The ways in from
outside are `fask` and `dask`, where the user gives the path, not the script.

- **`workdir(name)`** is a single folder name, created inside the user's game
  collection. It cannot contain `/` or `\`, cannot be `.` or `..`, and cannot
  start with a dot or contain control characters.
- **Without `workdir`** the script runs in a scratch folder under the config
  folder, removed at the end, and needs no collection. That is for a script
  that installs a [shared library](#shared-libraries) and builds no game:
  `json` and `build_config()` are errors there.
- **The collection** is the setting `library/gamesDir`, or
  `apply --into DIR`. With neither, the command line refuses and the window
  and the kiosk ask. A projectile cannot change it.
- **An existing folder is refused**, unless it holds an unfinished run of this
  same projectile. A projectile therefore cannot write into a game you have.
- **Path arguments** cannot be absolute, or contain `..`, `\`, a drive letter
  or a control character. Those are errors before the script runs when the
  path is a constant, and at run time otherwise.
- **Symlinks are checked on disk.** Each path is resolved before use and
  refused if it leaves the working folder, so an unpacked `saves -> /etc`
  cannot be written through.
- **`.projectile/` is reserved.** It holds the state of the run, and no path
  argument can reach it.
- **`CI`, as an extra last argument,** makes a call's paths match whatever
  case is on disk. It works with `fexs`, `fcpy`, `fmov`, `fput`, `frem`,
  `frdr`, `flib`, `verify`, `unpack`, `pack`, `strip_data_track` and `fpch`, such as `fcpy(from, to, CI)`
  or `unpack(file, dir, globs, CI)`, and is an error anywhere else. Each part of
  the path that is not there as written is taken as it is spelled on disk,
  if it is there in another case. So `unpack("cd1/_setup/data1.hdr", "cab/",
  CI)` reads `cd1/_SETUP/DATA1.HDR` from one release and
  `cd1/_setup/data1.hdr` from another. Parts that are not there at all stay
  as written, so `fput(text, "_setup/new.txt", CI)` writes into an existing
  `_SETUP`, or makes `_setup`. An exact match always wins. Two names that
  differ only in case, with neither exact, are a hard failure. Globs and the
  folders `unpack` writes into already ignore case, with or without `CI`.
- **`trebucket.json` in the folder's root** cannot be written by a path
  argument, and `unpack` skips it. Only `build_config()` writes it, after the
  checks and the question in [the game entry](#the-game-entry).

## 10. Built-in functions

Built-ins print their own messages. A script cannot change or hide them.

Arguments always go from source to destination: `fput(text, path)`,
`fcpy(from, to)`, `fmov(from, to)`, `unpack(file, dir)`, `pack(dir, archive)`.
Any built-in added later follows the same rule.

Failures come in two kinds. A **soft** failure returns `false` so the script
can carry on, and the final report lists it with its reason. A **hard**
failure stops the run.

Passing `false` where a built-in needs a string is a hard failure, because the
message that explains it has already been printed. So a failed `fget` stops
the run at its first use and cannot turn into an empty `fput`. The first argument of `verify`
is the one exception.

### Getting files

`fget`, `fask`, `fint` and `fbnd` all put a file in the root of the working folder,
not executable, and return its file name (a string). A script can use that
return value or write the name itself. `fcpy` and `fmov` then put the file
where it belongs.

The name comes from the resource, never from the server: the last part of the
URL or path, or the name of the release asset. It is checked like any path
argument. If a name is already taken by a different resource, that is a hard
failure. A repeat run reuses a file that came from the same resource.

**`fget(resource, strategy)`** returns the file name, or `false` on a soft
failure. Both arguments must be constants. Every failure has its own message:
hostname, connection, TLS, HTTP status, GitHub's rate limit, timeout, disk
full, size limit.

| Strategy | Resource |
|---|---|
| `url` | An `http` or `https` URL |
| `github_release` | `owner/repo[@tag] glob`; without a tag the latest release; the glob must match exactly one asset |
| `ia` | `identifier/path` on the Internet Archive |
| `local` | A known file name, looked up in the folders given with `--from DIR`; the window and the kiosk look beside the projectile |

The network is used only with `apply --fetch`. Without it, `url`,
`github_release` and `ia` return `false` and say why.

**`fget` looks in the pinned main bundle first** (never a named one), for every strategy, before the
network and before `--from` folders. Only files at the root of the bundle
count. A `url`, `ia` or `local` resource matches the file with the name it
would land under. A `github_release` glob must match exactly one root file;
matching none or several, it goes to the network as usual. A file taken
from the bundle lands under the same name, says "Bundled file ..., instead
of getting ...", and is recorded as `bundled`, like a file from `fint`.

**`fask(text)`** asks the user for a file and returns its name, or `false`
if they cancel, which is a soft failure. `text` must be a constant. It prints
`text` and reads a path on a terminal, and opens a file picker in the window
and the kiosk. The path can be anywhere, because the user gives it, not the
script. The file must be a regular file. It is copied into the working folder
before anything else happens, and everything after that, `verify` included,
works on the copy. For an Inno Setup installer, the `name-1.bin`,
`name-2.bin`... beside it are copied too (section on installers below). The original is never touched. A repeat run reuses the copy
without asking. `--file "text=PATH"` answers it ahead of time; see section 11
for a run with nobody to ask.

**`dask(name)`** asks the user for a folder and copies everything in it into
the folder `name` in the working folder. It returns `name`, or `false` if
they cancel or give something that is not a folder (soft failures). `name`
is a constant path inside the working folder, and nothing may be there yet;
that is a hard failure. It is for a game that comes as a folder, not an
archive or an installer: a store client's download, or a copy installed
long ago. The person sees the script's `echo` lines above it, so say there
which folder you need and where it usually is:

```
echo("Download My Game in your store's client, then give its folder (usually ~/Games/My Game).");
dask("mygame-vanilla");
verify("mygame-vanilla/GAME.EXE", "sha256:...");
pack("mygame-vanilla", "mygame-vanilla.7z");
frdr("mygame-vanilla");
```

On a terminal it reads a path, and the window and the kiosk open a folder
picker. Subfolders, files and their permissions are copied. A link goes as a
link when it is relative and stays inside the folder; any other link, and
anything that is neither a file nor a folder, is left out, and the run says
how many. A name a script could not use (not UTF-8, a backslash, a control
character) stops the run. The copy is made beside the run's state and put in
place when it is complete, so a stopped run never leaves half a folder. The
folder given cannot hold the working folder or be inside it, and it is never
changed. A repeat run keeps the copy without asking. Nothing in it is
verified by itself: `verify` the files that matter. `--file "name=FOLDER"`
answers it ahead of time.

**`fdsc(text, formats)`** asks for one disc and returns the name of its
image in the working folder, or `false` if the user cancels or the disc
cannot be had (soft failures). `text` is a constant, like `fask`'s.
`formats` is a constant comma list of the images the script takes:
`"iso"`, `"cue"`, `"mds"`, for example `"iso,cue"`. A game with two CDs calls
it twice. The answer is either of:

- **An image the user has.** A `.iso`, a `.cue`, or a `.mds`, whose extension
  must be in `formats`. The files a `.cue` or `.mds` names (its `.bin`,
  `.mdf`) are found beside it, whatever their case, and copied in with it.
  All keep their own names. They need trust like any file from `fask`, and a
  `disc-sha256:` hash checks the disc whatever the format.
- **A CD drive** (`/dev/sr0`): the disc in it is ripped into the working
  folder, named after its volume label (`GAME_CD2.cue` with `GAME_CD2.bin`;
  `-2` and onwards when the name is taken). A disc with only a data track
  becomes a `.iso` when the script takes one. A disc with audio tracks
  becomes a `.cue` with one `.bin`, read raw by `cdrdao`. When the script
  takes only `"iso"`, its data track is ripped as `.iso` and the run says
  the audio was left out. `.mds` images are not made here, nor are discs
  with more than one session.

When `whipper` is installed and set up for the drive (its `whipper.conf`
has the drive's `read_offset`, which `whipper offset find` writes), it reads
the audio tracks a second time, corrected for the drive's read offset and
checked against AccurateRip, and its tracks replace cdrdao's in the `.bin`.
A track whipper did not read whole, to the sector, keeps cdrdao's audio, and
the run says which. whipper looks the disc up on MusicBrainz and
AccurateRip; the prompt says so before anything is ripped. Reading its
`.flac` files needs `flac`. Without whipper the audio is cdrdao's, as the
drive read it.

While they read, the run shows how far each has got and passes on what they
say that matters: the track being read, read errors (the first one at once,
then a count every 500 sectors, since a scratched disc can go on for hours),
whipper's check of each track (read twice, the reads compared), a rip
quality below 100%, the AccurateRip result, and their warnings. A disc
AccurateRip does not know is said once, not once per track. cdrdao's
sector-by-sector positions are left out, and so is what does not bear on the
audio (whipper's MusicBrainz names, its closing the tray). When sectors could not be
read, the run checks them against the disc's files and says either that every
file is whole or which files are damaged.

A disc with SafeDisc copy protection (its `00000001.TMP` in the root) has
unreadable sectors on purpose, outside its files. The run says that
trebucket cannot make a redump-exact image of it, though the files in the
image are whole and playable. While cdrdao reads, the drive is told to try
each sector once instead of its usual dozens of times, which would take
hours (a setting that is not saved in the drive and is set back afterwards). With no terminal (output
to a file), the progress is a line every tenth of the way, at most one every
five seconds.

`cdrdao` and `whipper` are the runners of those names if they are set, else
the programs on PATH. With no cdrdao the run asks for its path, as it does
for `innoextract`; it must answer as cdrdao does when run without arguments.
The rip is checked against the table of contents the drive reports before
it is kept. In the window and the kiosk the prompt lists the drives beside
*Choose image…*; on a terminal it lists them by number. `--file
"text=/dev/sr0"` rips ahead of time, `--file "text=PATH"` gives an image.
A repeat run reuses the disc while all its files are still there.

**`fflp(text, formats)`** asks for one floppy disk the same way and returns
the name of its image in the working folder, or `false` (soft). `formats` is
a constant comma list of `"ima"`, `"img"` and `"imd"`. The answer is either
of:

- **An image the user has**: a `.ima` or `.img` (the disk's sectors, as
  `dd` or WinImage write them) or a `.imd` (ImageDisk), whose extension must
  be in `formats`. It is copied in under its own name and needs trust like
  any file from `fask`.
- **A floppy drive** (`/dev/fd0`, or a USB drive, which shows once a disk is
  in it): the disk is read sector by sector into a `.ima` named after its
  volume label (`DISK_1.ima`; `floppy.ima` without one), or a `.img` when the
  script takes only that. A sector that cannot be read after the drive's own
  retries is written as zeros, and the run says how many there were: the disk
  may be damaged or copy-protected. `.imd` images are not made here, so a
  script that takes only `"imd"` gets a soft failure for a drive.

`--file "text=/dev/fd0"` reads ahead of time, `--file "text=PATH"` gives an
image. A repeat run reuses the image while it is there.

**`fint(path)`** copies a file bundled in the projectile into the working
folder and returns its name. `path` is a constant, a path inside the zip, and
the file lands under its own name: `fint("patches/mygame.bps")` gives `mygame.bps`.
A path that is not in the zip is an error before the script runs.

**`fbnd(path[, name])`** copies a file from the pinned bundle (or the named
bundle `name`, a constant the script pins) into the working
folder and returns its name, like `fint`. `path` is a constant, a path
inside the bundle, and the file lands under its own name. Since a bundle is
optional, a missing one is a soft failure, not an error: with no bundle, a
bundle that is left out, or no such file in it, `fbnd` returns `false` and
says why. A script that calls `fbnd` must pin that bundle.

```
Icons = fbnd("cz/icons.bps") ?: fget("https://example.org/icons.bps", "url");
```

**`verify(file, hash...)`** returns a bool. Each hash must be a constant of
the form `sha256:`, `disc-sha256:`, `discfs-sha256:`, `floppy-sha256:` or
`floppyfs-sha256:` plus 64 lowercase hex digits, or `redbook:` plus audio
track lengths; several mean any of them.
`verify(false, ...)` returns `false` silently. One call takes hashes that ask
(`sha256:`, `disc-sha256:`, `floppy-sha256:`) or ones that do not
(`discfs-sha256:`, `floppyfs-sha256:`, `redbook:`, below), not both. On a mismatch it
prints:

```
The hash of the downloaded file does not match the known one. It may mean a
new version of the component with untested compatibility, or compromised
files. It is recommended to inspect <full path> manually.
  known:    sha256:...
  received: sha256:...
Do you wish to proceed at your own risk (Y/N)?
```

Y returns `true` and records the file in the provenance file (section 12). N
returns `false`. There is no default answer, so Enter alone does nothing.

A `disc-sha256:` hash is for a disc image (`.iso`, `.cue`, `.mds`, or a bare
`.bin`, `.img` or `.mdf`). It covers the disc's file system, not the file: the
2048 bytes of user data in each sector of the first data track, as many
sectors as its ISO 9660 volume descriptor says. So every good rip of one disc
has the same hash, whether it is an `.iso`, a `.cue` with raw sectors, an
`.mds`, or a rip that kept extra sectors after the file system. Audio tracks
are left out: two drives rarely read audio to the same bytes. A match also
vouches for the data file a `.cue` or `.mds` names. On a mismatch the prompt
says that the file system does not match, and shows the disc hash received. A
rip that ends before its file system does is reported as cut or damaged.

A `discfs-sha256:` hash is for telling discs apart, and never asks. It covers
the files on the disc, not its sectors, so two pressings, a CD-R copy with a
rebuilt file system, or a rip that kept or dropped copy-protection padding
match as long as every file is the same. It is the SHA-256 of a manifest with
one line per folder or file, sorted by path:

```
D\0PATH\n
F\0PATH\0SIZE\0SHA256\n
```

`PATH` is the path `unpack` would write (Rock Ridge names if the disc has
them, else Joliet, else ISO 9660), with ISO 9660 version numbers (`;1`) and a
trailing `.` dropped, in upper case, since DOS and Windows read discs
regardless of case. `SIZE` is in decimal and `SHA256` is lowercase hex. A
folder that holds files counts, and so does an empty one. Dates, attributes,
the volume label, where files lie, sectors outside files and audio tracks are
not in it.

Audio can be checked as well, by length only: no two masters, rips or copies
of one CD have the same audio bytes. `+audio:` and each audio track's audible
length in seconds follow the hash, as in
`discfs-sha256:4f1a...9c2e+audio:182.5,140.2,211.0`. A track is measured
from its first to its last sound louder than -66 dBFS, so gaps, pregaps and
the silence a master pads a track with do not count, and neither does a click
of under 0.2 s at either end with 0.5 s of silence or more before the music
(a CD-R copy has one at every track boundary). The disc must have exactly
that many audio tracks, each within 0.5 s of its length. Without `+audio:`
the audio is not looked at, not even how many tracks there are.

A `redbook:` check is those audio lengths alone, as in
`redbook:182.5,140.2,211.0`, for a script that needs a disc's music and not
its data track, which may hold anything: another release's files, a rebuilt
or stripped file system, none at all. It is measured and matched just as
`+audio:` is, track count and each length within 0.5 s, so pressings with
small mastering faults still match, and it never asks. A match vouches for
the audio only: `strip_data_track()` with no `keep` list (stubs are fine) takes the image
with no prompt, but `unpack`, or `strip_data_track()` with a `keep` list,
gives it the "no known hash" prompt, since they take files from a data
track nobody checked. A floppy, or a disc with no audio tracks, never
matches.

```
Cd2 = fdsc("My Game CD 2", "cue");
if (verify(Cd2, "redbook:182.5,140.2,211.0,95.7,164.3,128.9,150.1,176.4")) {
    strip_data_track(Cd2, "cd2/music.cue");
}
```

A match returns `true` and marks the image verified, and with it the data
file a `.cue` or `.mds` names. A mismatch returns `false` and records
nothing: it prints no prompt, and a file that is not a disc image, or a disc
with no file system, does not match either. So a script can ask what release
it was given:

```
Cd2 = fdsc("Insert My Game CD 2", "iso,cue,mds");
if (verify(Cd2, "discfs-sha256:4f1a...9c2e")) {
    Release = "first";
} else if (verify(Cd2, "discfs-sha256:a83b...07d1")) {
    Release = "budget";
}
```

An image no hash matched is still unverified, so `unpack` gives it the
"no known hash" prompt.

A `floppy-sha256:` hash is for a floppy image (`.ima`, `.imd`, or a `.img`
of 4 MiB or less with no ISO 9660 volume descriptor, which is a CD). It is
the SHA-256 of the disk's sectors in order, as a `.ima` holds them, so a
`.ima`, a `.img` and a `.imd` of one disk have the same hash: an ImageDisk
file's compressed sectors are expanded, and its sectors are put in order
whatever the interleave. A sector the `.imd` has no data for counts as
zeros. It asks on a mismatch, as `disc-sha256:` does, and the prompt says
that the floppy's sectors do not match.

A `floppyfs-sha256:` hash is the floppy's `discfs-sha256:`: the same
manifest, made from the disk's FAT12 or FAT16 file system, and it never asks.
Paths are the long (VFAT) names where the disk has them, else the 8.3 names
read as code page 437, in upper case like a disc's. Deleted files and the
volume label are left out. It takes no `+audio:`. A disc's hash never
matches a floppy, nor a floppy's a disc. A floppy with no FAT file system
(a game's own format, a copy-protected boot disk) has only a
`floppy-sha256:`.

`trebucket projectile hash <file>` prints every hash of a file (the
`discfs-sha256:` one with its `+audio:` lengths and the `redbook:` check, ready to paste, or a
floppy's two hashes) and the disc's track list. `trebucket projectile hash
<image> <image>` compares two disc or floppy images file by file: what only
one has and which files differ.

**A file must be verified or accepted before use.** Files from `fint` are
part of the projectile and need neither. Neither do files from a pinned
bundle, main or named, whether `fbnd` or `fget` took them: the script pins the bundle's
hash, so its files are as trusted as the script. A `verify` the script runs
on one still checks it, and a mismatch prompts as usual. For any other file with no `verify`
behind it, `unpack` and `pack` show the same prompt with "no known hash" in
place of the comparison. A file answered N is a hard failure if a
script goes on to use it.

`fcpy` and `fmov` do not prompt: the file's state follows it to the new path.
A file nothing used stays unverified, and the report at the end lists it with
its hash.

### Building the folder

| Function | Does | Failure |
|---|---|---|
| `unpack(file, dir[, globs])` | Unpacks into `dir`. `globs` is a space-separated list of files to take. Handles what libarchive reads (zip, 7z, tar and others), Inno installers (through `innoextract`), InstallShield cabinets, Buka `.dat` archives, disc images (below) and floppy images (their FAT file system) | hard |
| `fcpy(from, to)` | Copies a file inside the working folder, creating folders and replacing `to`. A `.cue` or `.mds` takes its track files along (below). A folder is copied with everything in it, merged into `to` (below) | hard |
| `fmov(from, to)` | Moves a file inside the working folder, creating folders and replacing `to`. A `.cue` or `.mds` takes its track files along (below). A folder is moved with everything in it, merged into `to`, and `from` is removed (below) | hard |
| `pack(dir, archive[, level])` | Packs `dir` into `archive` and leaves `dir` as it is (`frdr` removes it). `archive` ends in `.zip` or `.7z`, which sets the format. `level` is `"store"`, `"fast"`, `"normal"` (the default) or `"max"` | hard |
| `fput(text, path)` | Writes `text` to a new file, creating folders and replacing `path` | hard |
| `frem(path)` | Removes a file. A link goes itself and what it points at stays. Folders are refused: that is `frdr` | soft if nothing is there, else hard |
| `frdr(path)` | Removes a folder and everything in it. A link to a folder is refused, and so is the working folder itself | soft if nothing is there, else hard |
| `fexs(path)` | Returns `true` if a file, folder or link is at `path`, else `false`. Prints nothing | hard, for a path that is refused |
| `fpch(target, patch[, to])` | Applies a patch (below): a `.bps` to the file `target`, in place or into `to`; a `.patch`/`.diff` or an RTPatch `.rtp`/`.exe` to the folder `target`, in place. Returns `true`, or `false` when the files are not the ones the patch was made from, and then nothing is written | soft when the files do not fit the patch, else hard |
| `strip_data_track(cue, to_cue[, keep[, stub]])` | Writes a small copy of a disc image: the audio tracks as they are, and a data track that holds only the files matching `keep`, and the files matching `stub` as empty files (below). Returns `true`, or `false` when a pattern in `keep` or `stub` matched nothing | soft for a pattern that matches nothing, else hard |

**Installers.** A file that libarchive cannot read and that starts as a
Windows program does is handed to `innoextract`. A big installer keeps its
data in `name-1.bin`, `name-2.bin`... beside the `.exe`. `fask` copies those
in with the `.exe` when it is given one, so the script asks only for the
`.exe`; slices brought in any other way must be in the same folder as it.
They need the same trust as the `.exe`: `verify` each by its name, or the
user is asked about each one that has no known hash. What `innoextract`
leaves is taken as it is: the game's files at the top, and the installer's
own folders beside them, such as GOG's `__redist` and `commonappdata`, for
the script to `frdr`:

```
Exe = fask("Your GOG offline installer (the .exe)");
unpack(Exe, "game/");
frdr("game/__redist");
frdr("game/commonappdata");
```

`innoextract` is the runner of that name if one is set, else the one on PATH.
With neither, the run asks for its path, as `fask` asks for a file (`--file`
answers it ahead of time, or set it with `trebucket config runner innoextract
PATH`). The path must be absolute, and the program must answer `--version` as
innoextract does; it is then saved as the runner. A runner that points
nowhere is an error, not a new question.

**InstallShield cabinets.** `unpack` reads the `data1.hdr` + `data1.cab`,
`data2.cab`... sets of InstallShield 5 and later, read by trebucket itself:
nothing is run and no other program is needed. Give it any file of the set;
the others are found beside it, whatever their case, up to the first missing
number, and they need the same trust as the file given, since all of them are
read. The files come out as `<file group>/<directory>/<file>`, as the cabinet
names them (`Program Files/DATA/BITMAPS.LOD`), and `globs` match those paths.
Each file's size is checked, and from InstallShield 6 on its MD5 too. Names
that are not ASCII are read as Windows-1252, or as UTF-16 in the cabinets
that store them so. A file whose part in one volume ends exactly at that
volume's end is read on into the next, which `unshield` 1.6.2 cannot do. A
cabinet straight off a disc image takes two steps:

```
Cue = fask("The .cue of CD 1");
unpack(Cue, "cd1/");
unpack("cd1/_setup/DATA1.HDR", "cab/", "Program?Files/**");
frdr("cd1");
```

The path is spelled as the disc spells it. Globs are separated by spaces, so
a space in a name is matched with `?` (any one character but `/`).

**Buka `.dat` archives.** `unpack` also reads the one-file packages of Buka's
own installer, as on some Russian collector's editions
(`game.dat`, `DATA2.DAT`), by itself. They are told apart by their content, not
their name: a big-endian file count and directory offset, the files stored
whole, and a directory of 40-byte entries that ends at the end of the file.
Names are read as Windows-1251 and their `\` as `/`, so `DATA\levels.pak`
comes out as `DATA/levels.pak`, and `globs` match that.

**Disc images.** `unpack` reads `.iso`, a `.cue` with its `.bin`, a `.mds`
with its `.mdf`, and a bare `.bin`, `.img` or `.mdf`: raw or cooked sectors
(2048, 2336, 2352, or 2448 with subchannel), mode 1 or mode 2. What is read is
the first data track, and only its ISO 9660 file system, with Joliet or Rock
Ridge names where the disc has them. Audio tracks are not read, nor is a
UDF-only DVD. A `.cue` may name its data file with any path; only the last part
counts, and it is looked for beside the `.cue` in any case, so `FILE
"C:\GAMES\GAME.BIN"` means `game.bin` next to it. The data file needs the same
trust as the `.cue`, since it is what is read.

**Folders.** When `from` is a folder, `fcpy` and `fmov` take everything in
it into the folder `to`. If `to` is not there it is made; if it is, the two
are merged: a file of the same name in `to` is replaced, and anything else
already in `to` stays. `"."` as `to` means the working folder itself, so
`fmov("fanpatch/app", ".")` lifts a folder's contents to the top. With `CI`,
each name inside is matched in any case, as in [Paths](#9-paths), so
`fmov("app/Data", "game/data", CI)` merges into an existing `game/DATA`.
Links go as links, with the same target; one that would then lead outside the
working folder stops the run. A verified file stays verified where it goes.
The run stops if `to` is a file, if a folder meets a file of the same name on
the other side (either way round), if `to` is inside `from`, or if `from` is
the working folder. A file inside that cannot be written at its new path
(`trebucket.json` at the top, or the run's own `.projectile`) stops it too.

**Track files go along.** `fcpy` and `fmov` of a `.cue` or `.mds` also copy
or move the files it keeps its tracks in, those that are beside it, into the
folder of `to`. A `.cue` names its files, so they keep their names (as they
are spelled on disk), and only the `.cue` takes the new name. An `.mds` that
says `*.mdf`, as Alcohol writes them, means its own name, so the `.mdf`
takes the new name too: `fmov("Disc.mds", "cd2/game.mds")` leaves
`cd2/game.mds` and `cd2/game.mdf`. A track file that is not there is left
out, with no error.

**Stripping the data track.** A game that plays its music from the disc
needs the audio tracks, but rarely the hundreds of megabytes on its data
track. `strip_data_track(cue, to_cue[, keep[, stub]])` reads a `.cue` whose first
track is data and the rest audio, and writes `to_cue` with one `.bin` of the
same name beside it (`cd2/music.cue` and `cd2/music.bin`):

```
Cue = fdsc("CD 2", "cue");
strip_data_track(Cue, "cd2/music.cue", "anims/*.vid", CI);
frem(Cue);
```

- The audio tracks are copied byte for byte from their first index and keep
  their numbers, so a game that asks for track 5 still gets the same music.
  Their pregaps stay as the `.cue` has them, in the file or as `PREGAP`.
- The data track stays as track 1, rebuilt as `MODE1/2352` with its own error
  correction, at least 300 sectors (four seconds) long. It holds only the
  files `keep` matches and the folders they are in. Without `keep` it holds
  an empty file system. Everything else goes: the other files, SafeDisc's
  unreadable sectors, the padding.
- `keep` is a space-separated list of globs, matched in any case, against
  the Joliet names if the disc has them, else the ISO 9660 names without
  `;1`. A pattern that matches nothing is reported and the run goes on.
- `stub` is a list of globs too. The files it matches stay on the disc as
  empty files, under the same names and dates, which costs nothing. That is
  for a game that finds its disc by checking that a file is there (Might
  and Magic VII opens `anims\magic7.vid` on every CD drive and plays its
  music from the first one where it can). A file that `keep` matches as
  well is kept whole. To stub files and keep none, pass `""` as `keep`:

  ```
  strip_data_track(Cd2, "cd2/music.cue", "", "anims/magic7.vid", CI);
  ```

  Stubs take no data from the track, so an image that only a `redbook:`
  verify vouches for still strips with no prompt.
- The volume label, dates, publisher and the other fields of the volume
  descriptors stay as they were, and so does the serial number Windows
  shows for the disc. The El Torito boot record and Rock Ridge names are
  left out, and the run says so.
- A file split into several extents (over 4 GiB) or interleaved is refused.
  So is a disc with more than one data track, and a `to_cue` that would
  write over the image being read.
- The `.cue`'s global lines (`CATALOG`, `TITLE`, `REM`...) are kept, and so
  are its line endings.
- With no `keep` list, a `redbook:` match is all the trust it needs, since
  only the audio and the volume descriptors are taken.

**Patching.** Scripts do not edit files byte by byte; a change is a patch,
read by the same code that applies a version's `patches` in
`trebucket.json`. `fpch(target, patch[, to])` applies one while the script
runs, for a file the script makes and the layers never see, such as an
executable rebuilt from what the person has. A patch for the game as built
still belongs under `patches`, where the layers stay as they came.

- A `.bps` patch changes one file. `target` is that file; it is patched in
  place, or the result is written to `to` and `target` stays as it was. The
  file must be the one the patch was made from: the same size and CRC32.
- A unified or git patch (`.patch`, `.diff`, read with one leading path part
  stripped, as `git apply` does) or an RTPatch (`.rtp`, or a self-applying
  `.exe`) changes a folder: `target` is the folder, patched in place, all or
  nothing. Paths match in any case. An RTPatch leaves alone a file that is
  already patched and skips a file that is not there, as under `patches`.
- When the files are not the ones the patch was made from, `fpch` reports
  it, writes nothing and returns `false`, so a script can try one patch and
  then another:

```
fint("gog-to-original.bps");
fint("fanpatch-to-original.bps");
Exe = fask("GAME.exe from your copy");
fcpy(Exe, "game/GAME.exe");
if (!fpch("game/GAME.exe", "gog-to-original.bps")) {
    fpch("game/GAME.exe", "fanpatch-to-original.bps");
}
```

- A patch that cannot be read, is damaged, or is of a kind trebucket does
  not apply, and a `target` that is a folder where a file is wanted (or the
  other way round), stop the run.
- The patch and every fetched file it reads need the same trust as for
  `unpack`. What `fpch` writes is the script's own work, like `unpack`'s.

### Talking to the user

| Function | Does |
|---|---|
| `ask(question)` | Asks Y/N and returns a bool: Y is `true`, N is `false`. `question` must be a constant. `--answer "question=Y"` answers it ahead of time |
| `echo(text)` | Prints a line |
| `stop(text)` | Prints the text and ends the run as stopped |

```
applyPatch = ask("Do you want a fan patch to be applied?");
```

What a script prints appears as it is, with no label, among trebucket's own
lines.

### Shared libraries

A shared library is a set of files many games use, such as a DirectDraw
wrapper, a Glide emulator or a runtime. It is kept once, in the config folder
under `libs/<name>/<version>/`, and a version takes it as a layer:
`{"lib": "cnc-ddraw"}`, or `{"lib": "cnc-ddraw", "version": "7.1.0.0"}` for
that version only (see `trebucket help lib`).

**`flib(from, name)`** installs the folder `from` as the library `name` and
returns `true`, or `false` on a soft failure. `name` is a constant:
lowercase letters, digits and `. _ + -`, up to 64. `from` holds at its top:

```
lib.json        {"version": "7.1.0.0", "description": "...", "licence": "MIT",
                 "url": "https://...",
                 "wine": {"dllOverrides": ["ddraw=n,b"], "registry": ["x.reg"]}}
x.reg           each registry file lib.json names
...             everything else is what the layer adds to the work dir
```

Only `version` is required. The library's DLL overrides go in front of the
version's own, and a DLL the version names itself is left to it; of two
libraries the later layer wins. Its registry files are imported before the
version's own. Library layers are for layers mode only.

An emulator's library can also carry what every game on it shares: a
`gamepad` map (under the game's and version's own, and it maps the versions
that take it without a `gamepad` of their own), and `saveStates`,
`pauseKeys` and `pause` for the kiosk's PS menu (the version's fields win).
They are written as in trebucket.json (docs/trebucket-json.md) and checked
when the library is installed.

`flib` **always asks**, on every front end, and shows what it installs: the
manifest, the overrides, every line of every registry file, and every file
with its sha256. It says which game versions would take it, and when it
replaces an installed version with different content. Nobody to ask means
exit 6 and `need.kind` `library`, with a hash for `--accept` that covers the
whole library. N is a soft failure, and nothing is installed. An identical
library already installed is reported as such, with no question. A version
that comes with trebucket cannot be replaced.

```
projectile(1, "cnc-ddraw", "7.1.0.0");
Zip = fget("FunkyFr3sh/cnc-ddraw@v7.1.0.0 cnc-ddraw.zip", "github_release");
if (!verify(Zip, "sha256:0b13ab89a64c9918189b1dadd449ef6ed3cb3b7b19cabd96d8adbd95505bb908")) {
    stop("cnc-ddraw was not installed.");
}
unpack(Zip, "cnc-ddraw/");
Manifest = fint("lib.json");
fmov(Manifest, "cnc-ddraw/lib.json");
flib("cnc-ddraw/", "cnc-ddraw");
```

trebucket comes with this projectile: `trebucket projectile apply cnc-ddraw
--fetch` installs it.

### The game entry

`trebucket.json` is built up by assignments to `json`, a pseudoarray with the
shape of the file, every key of [its schema](trebucket-json.md) included. The
last statement of the script is `build_config()`. A script without either just
builds a folder.

```
json['id'] = "mygame";
json['title'] = "My Game";
json['year'] = 1999;
json['isMultiplayer'] = false;

if (havePort) {
    json['versions'][1] {
        ['id'] = "port";
        ['executable'] = "./openport";
        ['arguments'][] = "--data-path";
        ['arguments'][] = "{root}";
        ['source']['type'] = "layers";
        ['source']['layers'][1]['path'] = GogLayer;
        ['source']['layers'][2]['path'] = "openport";
    }
}
if (haveFix) {
    json['versions'][2] {
        ['id'] = "gog";
        ['runner'] = "wine";
        ['executable'] = "GAME.exe";
        ['wine']['drives']['d']['path'] = "{root}";
        ['wine']['drives']['d']['type'] = "cdrom";
        ['source']['type'] = "layers";
        ['source']['layers'][1]['path'] = GogLayer;
        ['source']['layers'][2]['path'] = FpLayer;
    }
}

build_config();
```

- **`json` can only be written.** It cannot be read, passed, or assigned to as
  a whole, so a script cannot make decisions from it. The last assignment to a
  key wins. A key that holds a value cannot then hold keys, or the other way
  round.
- **Keys are constants,** so a mistyped one is an error before anything runs.
  Key and value are checked against the schema at once where the value is
  known, and at the assignment otherwise.
- **Numbers in `[ ]` are labels to sort by, not positions.** `build_config()`
  sorts them and closes the gaps, so a skipped `if` leaves a valid array, and
  the number in an error message is the one in the script.
- **`[]` adds to a plain list,** in the order the script reached it. A list of
  objects keeps its numbers, since its fields need the same one.
- **A block** is shorthand: `json['a']['b'] { ['c'] = "x"; }` is
  `json['a']['b']['c'] = "x";`. It holds assignments only and does not nest, the
  keys before it are not `[]`, and `}` takes no `;`.
- **What a game runs must be a constant:** `executable`, `arguments`, `pre`,
  `post`, `runner`, `env` and `wine.binary`. That way `inspect` can list
  all of it, from every branch, before anything runs. Others can be computed,
  like a layer's path.
- **`schema` is filled in** and a script cannot set it. Text must be UTF-8.
  Paths must stay inside the game's folder, and a link's `url` is `http`,
  `https` or a file in the folder. `id` for the game and for each version comes
  from the script, and a game's `id` that the library already uses gets a
  number.

`build_config()` is called once, at the top level, as the last statement. In
order, it:

1. **Assembles** the document and checks it as `trebucket validate` would,
   minus finding programs on the `PATH`: those may be on another machine. Any
   error ends the run with nothing written.
2. **Settles the files.** A file still unverified gets its prompt now. If one is
   refused and the entry names it, or a folder above it, the run fails.
3. **Asks once more,** on every front end, showing the title and each version's
   command line, `wine.binary`, `pre`, `post` and `env`, one value to a line.
   Nobody to ask means exit 6 and `need.kind` `config`, with a hash for
   `--accept`. That hash covers the entry as the script built it, so accepting
   one entry says nothing about a different one. N stops the run; the folder
   stays unfinished and a later apply asks again.
4. **Pins** each layer: `sha256` for an archive and `contentHash` for both
   archives and folders, computed here, so `trebucket verify` can tell later.
   A library layer without a `version` gets the newest one installed.
5. **Writes** `trebucket.json`, adds the folder to the library and reports the
   game's `id` and `title`.

## 11. How a run goes

1. **Check.** The whole script is parsed and checked: syntax, unknown names,
   argument counts, constants, hash format, literal paths.
   Errors look like `projectile.txt:12:8: unknown function 'fgte'`. Nothing is
   fetched or written if any is found.
2. **Preview.** `projectile inspect <file>` stops here. It reads only, and
   shows the script, every URL and hash, the questions, the bundled files and
   whatever the game could run, every branch of the script included. With
   bundles it shows, for each, the pins, whether its file is there and
   trusted, its files and the paths `fbnd` reads, and each `fget` the main
   bundle would supply instead (JSON: `bundles`, one object per bundle with
   `name` "" for the main one, and a get's `inBundle`). A get the bundle supplies
   needs no download, so the window does not ask about the network for it.
   `apply`, the window and the kiosk show the same first, with this line at
   the top:

   > Projectiles, like all software, can be careless or hostile. Inspect this
   > one or get it from someone you trust. trebucket tries to protect you,
   > but can't guarantee it.

3. **Run.** The statements run in order. If a run fails or stops, the folder
   stays marked unfinished. Running the same projectile again starts from the
   top, and files already fetched are found again.

Every front end runs the same thing, the command line:

| | Runs it with | Prompts |
|---|---|---|
| Terminal | `trebucket projectile apply` | In the terminal |
| Window | The Projectile button in the toolbar | A terminal box for the output, dialogs for Y/N, files and folders |
| Kiosk | Settings, System, for those who can manage profiles | The same, driven by keyboard or pad |
| MCP | `projectile_inspect`, `projectile_apply` | None; the answers are arguments |
| Scripts | `apply --events` | JSON lines on stdin and stdout |

**A prompt nobody can answer stops the run.** With no terminal, or with
`--json`, or over MCP, a run stops at the first prompt, says what it needs and
exits 6. Run it again with the answer and it goes on from there, since the
files it got are found again. Nothing takes an answer for granted: `--yes`
answers no prompt. `--accept sha256:<actual hash>` (or `disc-sha256:`) approves one file, game
entry or library ahead of time, `--answer` a question, `--file` a path. Over MCP these are the user's
decisions; the tool's description tells an agent so.

**Downloads need consent.** The terminal and MCP need `--fetch`. The window
lists every URL and has a tick box for it, ticked by default; the kiosk offers
to run with or without downloads.

**The script starts nothing.** Nothing in a run can start another program
except the fixed `innoextract` call, the fixed `cdrdao`, `whipper` and `flac`
calls of a disc rip, and the check of a runner the person points at. `apply` is refused while
`security/codeExecution` is forbid, on every front end; `inspect` still works.
Stopping a run from the window or the kiosk kills it; the folder stays
unfinished and a later run goes on.

## 12. Provenance

`.projectile/state.json` in the game folder records the projectile's name,
version and hash, each file with its resource, hash and state, accepted at a
prompt or not, and each folder `dask` copied with the folder it came from.

A library keeps `provenance.json` beside its `lib.json`: the projectile's
name, version and hash, the folder it was installed from, when, and the
library's hash (`key`, what `--accept` took) and `contentHash`.
`trebucket lib show` prints it.

## 13. Not yet

- **`trebucket verify`** does not read the provenance record yet. It should
  report a game built from an accepted file instead of passing it.
- **Licences:** where each bundled file's licence is declared, and whether
  packing refuses a file that matches a known hash, so a game cannot be baked
  in by accident.

## 14. Limits

| | |
|---|---|
| Script | 512 KiB |
| `if` nesting | 16 |
| Brackets in an expression | 64 |
| `fget` calls | 64 |
| `bundle()` pins, all names together | 16 |
| A string | 1 MiB |
| Steps in one `json[...]...` | 16 |
| Files in one library | 100000 |
