# Packages

Everything DeviOS installs comes in packages: the kernel, each driver add-on, each app, the fonts, the compiler. Each package is described by a small
text file in `pkg/`, the build turns that file into a manifest, and the installed system adds, updates and removes packages from your update feed while
it runs. This document is for you if you want to add or remove parts of DeviOS, or if you add a program or driver to the source and need to give it a
package.

There are two kinds of package on a DeviOS computer:

| | DeviOS's own packages (this document) | Alpine's packages |
|---|---|---|
| Where they come from | built from this source, published on your update feed | Alpine Linux's catalog, checked against Alpine's signatures |
| Described by | `pkg/<name>.pkg` | Alpine's own index |
| Command | `pkg` | `apk` |
| Document | here | [packages-alpine.md](packages-alpine.md) |

A DeviOS package can ask for Alpine packages (`depends = apk:NAME`, below), and a DeviOS file always wins over an Alpine file at the same path.

## Using packages

### In Software

Software (the app with id `update`) has three pages:

- **Updates:** the newest release on your feed, what it changes, and "Restart now" when a new kernel waits.
- **Programs:** one list of DeviOS's packages and Alpine's programs, with a search box and the filters Installed, To add, Everything and Parts of DeviOS.
  Install and Remove say first what else comes or goes.
- **History:** every update of this computer and what it brought, and going back to any build that your feed still has.

### With the `pkg` command

| Command | What it does |
|---|---|
| `pkg list` | every package of the release last applied, installed or not |
| `pkg list --installed`, `pkg list --available` | only the installed ones, or only those you can add |
| `pkg info NAME` | version, kind, summary, files, what it needs, whether an earlier version is kept |
| `pkg install NAME...` | adds packages and what they need, from the release last applied |
| `pkg remove NAME...` | removes packages; a required package, or one that an installed package needs, is refused with the reason |
| `pkg update` | fetches and applies the newest release (the same as `devios-update --apply`) |
| `pkg rollback NAME` | puts one package back to its version before the last change, and skips the newer version from then on |
| `pkg rollback` | puts the whole last update back (the same as `devios-update --rollback`) |
| `pkg restart` | restarts into a new kernel that waits for it |
| `pkg verify --strays [--all]` | lists files of packages that are not installed: in `/usr/bin`, `/usr/lib`, the boot jobs and the Start menu entries, or anywhere with `--all`. Exit status 1 when it finds some |
| `pkg verify --strays [--all] [--dry-run] --remove NAME...` | removes those files for each NAME. Never under `/home`, never a file of an installed package, and never while a program of that package runs |

`pkg install` of a package whose files are already on the drive, byte for byte, writes nothing and restarts nothing: it only records them as that
package's, so a later update or `pkg remove` can change them.

### Which packages a computer has

The installed system wants: every **required** package, every **default** package you have not removed, every package you installed, and what all of
those depend on. A package you removed stays removed through every update until you install it again.

- **Install media leave some packages out.** Packages with `default = 0` are never on a medium. The default packages named in
  [`pkg/feed-only.txt`](../pkg/feed-only.txt) (today `src`, `python3`, `git` and `base-shell`) are left off too, to keep the media small. A drive
  installed from a medium counts those as removed, so its first update fetches nothing extra. If `git`, `python3` or `bash` says "command not found",
  `pkg install git` (or `python3`, `base-shell`) brings it.
- **Packages for certain computers** have `section = On request`. Software and `pkg list` show such a package only where it is installed, or where a
  line of `/etc/devios/offers` is its name. `pkg install NAME` works on any computer.

### Updates and what restarts

Packages are applied in this order: data and libraries, programs, add-ons (modules), apps, live patches of the kernel, the kernel, and last
`/etc/devios-release`. Each kind is put in place its own way:

| Kind | What happens when it changes |
|---|---|
| `data`, `lib`, `program` | each file is written beside the old one and renamed over it; a running program keeps the file it opened |
| `module` | the add-on is reloaded from its new path while the computer runs ([addons.md](addons.md)) |
| `app` | the app restarts in place ([session.md](session.md)) |
| `core-patch` | the running kernel is patched live ([core-swap.md](core-swap.md)) |
| `core` | the new kernel and boot code are written; the computer starts them when **you** restart. Nothing restarts by itself |

A package that fails is put back as it was and its new version is marked bad (later updates skip it until you `pkg install` it); packages that depend
on it are left as they were, and the others go on.

### Files on the drive

| Path | What it holds |
|---|---|
| `/var/lib/dvpkg/installed/<name>.json` | each installed package's manifest |
| `/var/lib/dvpkg/state.json` | the release, the running kernel, packages you removed, versions that failed |
| `/var/lib/dvpkg/feed.json`, `feed.json.sig` | the release last applied, with its signature (`pkg install` uses it, checked again) |
| `/var/lib/dvpkg/manifests/<sha256>.json` | that release's manifests |
| `/var/lib/dvpkg/previous/<name>/` | the version before each package's last change (one level), for `pkg rollback` |
| `/var/lib/devios/update-files.txt` | every file of every installed package (Alpine's packages read it to know which files are DeviOS's) |

## Describing a package: `pkg/<name>.pkg`

Each package is one file in `pkg/`, named after the package. Here is a whole app package:

```make
# pkg/app-solitaire.pkg
name     = app-solitaire
kind     = app
summary  = Solitaire: the classic card game with big cards; one click moves a card
section  = Apps
required = 0
default  = 1
depends  = core sys-linux
app      = solitaire
files    = /usr/bin/dv-solitaire=build/apps/dv-solitaire \
           /usr/share/applications/solitaire.desktop=data/usr/share/applications/solitaire.desktop \
           /usr/share/icons/hicolor/48x48/apps/solitaire.png=data/usr/share/icons/hicolor/48x48/apps/solitaire.png \
           /usr/share/icons/hicolor/128x128/apps/solitaire.png=data/usr/share/icons/hicolor/128x128/apps/solitaire.png
```

### Syntax

The file is read like a makefile of assignments, by dvmake ([`user/build/dvmake.c`](../user/build/dvmake.c), `builtin_packages`):

- One assignment per line: `KEY = VALUE`. `KEY += VALUE` appends (to `depends` and `conflicts` with a comma, to the others with a space);
  `KEY ?= VALUE` sets the key only when it has no value yet.
- `#` starts a comment. A line that ends in `\` goes on in the next line.
- Values are expanded with the build's variables and make's functions: `$(KABI_HASH)`, `$(if ...)`, `$(wildcard ...)`, `$(foreach ...)`,
  `$(filter ...)`, `$(notdir ...)` and the lists of the makefiles in `mk/` (for example `$(TERM_CMDS)` in `app-terminal.pkg`).
- A key that is not in the table below is an error.
- `1`, `yes` and `true` are true; anything else is false.

### Keys

| Key | Needed | What it says |
|---|---|---|
| `name` | yes | the package's name: 1 to 47 characters of `a-z A-Z 0-9 - _ . +`. The file must be `pkg/<name>.pkg` |
| `kind` | yes | `core`, `core-patch`, `module`, `app`, `program`, `lib`, `data` or `meta` (below) |
| `summary` | | one line for Software and `pkg list`. The installed system keeps the first 95 characters |
| `section` | | the group in Software: `Apps`, `Commands`, `Data`, `Drivers`, `System`, or `On request` (see above). At most 15 characters |
| `required` | | true: always installed, cannot be removed |
| `default` | | true: installed on every computer unless you remove it |
| `depends` | | packages this one needs (below) |
| `conflicts` | | same form as `depends`; written into the manifest, not acted on yet |
| `app` | for `kind = app` | the app's id. Its Start menu entry must be `/usr/share/applications/<id>.desktop`, and one of the package's files. At most 31 characters |
| `exec` | | for an app: the command that starts it. Without it, `builtin:<id>` (an app compiled into the system) |
| `module` | for `kind = module` | the add-on's name, as the kernel knows it (`linux` for `linux.ko`) |
| `files` | yes, except `meta` | the files (below) |
| `optional` | | true: a package whose `files` expand to nothing is left out of the build, not an error (a port whose source archive the build did not have) |
| `abi` | | the kernel ABI hash that add-ons in this package were made for, when this build does not make them (below) |
| `sums` | | `DISK=SHA256` pairs for files that this build does not make (below) |

### Kinds

| Kind | For | Applied as |
|---|---|---|
| `core` | the kernel and the boot code (only `core`) | written; starts at your next restart |
| `core-patch` | live patches of the running kernel (`.dvlp` files) | applied live |
| `module` | one kernel add-on, `/lib/modules/$(KABI_HASH)/<name>.ko` | reloaded live |
| `app` | an app with a Start menu entry | its files replaced, the app restarted |
| `program` | commands and daemons | files replaced |
| `lib` | libraries and headers | files replaced |
| `data` | fonts, sounds, pictures, firmware, settings files | files replaced |
| `meta` | no files of its own, only `depends` | nothing to write |

### `depends`

Entries are separated by commas. An entry without `=` may hold several names separated by spaces, so `depends = core sys-linux` and
`depends = core, sys-linux` are the same. The forms:

| Entry | Means |
|---|---|
| `NAME` | the package NAME must be installed too |
| `NAME >= rN` | NAME in release version `rN` or newer (its own comma-separated entry, since it has a `=`) |
| `NAME = rN` | NAME in exactly version `rN` |
| `core abi=HASH` | the kernel must have that ABI hash |
| `apk:NAME` | the Alpine package NAME: it goes into `/etc/apk/world` when this package is installed, and Software's worker fetches it from Alpine ([packages-alpine.md](packages-alpine.md)) |

**At most 16 entries count.** The installed system reads the first 16 `depends` of a package and drops the rest without a word, and each entry may be
63 characters long. A longer list is split over several packages: `pkg-unix-tools` depends on `pkg-unix-tools-sys` and `pkg-unix-tools-net`
([unix-tools.md](unix-tools.md)).

Taking a package away does not take its `apk:` programs away; `apk del NAME` does.

### `files`

Entries are separated by white space; each is `DISK=SOURCE`:

| Entry | Means |
|---|---|
| `/usr/bin/x=build/apps/x` | one file: the path on the installed system, and the file in the source tree (relative to its top) that the build made or that is in `data/` |
| `/usr/share/sounds/=data/usr/share/sounds/` | a whole folder: every file under the source folder, sorted, up to 16 levels deep, files whose names start with `.` left out |
| `/usr/lib/firefox/firefox=@deployer` | bytes that this build does not make: the manifest gets no size or hash, and whatever publishes your feed fills them in from its own store (below) |

The rules:

- A disk path starts with `/`; `/`, `/.` and `/./...` are refused.
- **Every disk path belongs to exactly one package.** The build stops at a path that two packages name, and names both.
- A source file that is not there stops the build. To make a file depend on the build's options, wrap it: `$(if $(wildcard build/x),/usr/bin/x=build/x)`.
- Files under `/bin/`, `/sbin/` and `/usr/bin/` get mode 0755, all others 0644. There are no symbolic links in a package.
- A package with no files is an error, unless its kind is `meta` or it has `optional = 1`.
- Every file that DeviOS puts on a drive must belong to a package. `data/` goes onto the disk whole, so a file in `data/` that no package names would
  reach every computer and never be updated or removed.

### Files the build does not make: `@deployer`, `abi`, `sums`

Some packages carry bytes that are not built from this source: Alpine's files for Firefox and its libraries (`app-firefox`, `alpine-base`, written by
[`tools/alpine/alpinepkg.py`](../tools/alpine/alpinepkg.py)), and add-ons built from somebody else's open sources. They are listed as
`DISK=@deployer`, and whatever publishes your feed takes their bytes from its own store by SHA-256. Nothing of that kind is in this
repository.

- `sums = DISK=SHA256 ...`: each pair must match a line `DISK SIZE SHA256 MODE ORIGIN` of [`pkg/alpine-files.txt`](../pkg/alpine-files.txt). The
  build refuses a package whose sum differs, so a release never carries bytes other than the ones the recipe means.
- `abi = HASH`: the add-ons in the package were made for the kernel with that ABI hash. When the tree's kernel has another one, the build stops and
  says the add-ons have to be made again.

### `pkg/names.txt`

Every package is listed in [`pkg/names.txt`](../pkg/names.txt), one `<name> <kind>` line each. The build refuses a `.pkg` that is not listed, one
listed with another kind, and a listed name without its `.pkg`. The C code names no package (it finds the kernel by its kind), so a rename touches
only this file and the `depends` lines. `renamed <old> <new>` lines are allowed but not used yet: today a renamed package is removed and installed
again.

### A new package, step by step

1. Write `pkg/<name>.pkg`. Copy one of the same kind: `data-ca.pkg` (one data file), `app-solitaire.pkg` (an app), `mod-cdc-ncm.pkg` (a driver
   add-on), `pkg-unix-tools.pkg` (a meta package of Alpine programs).
2. Add `<name> <kind>` to `pkg/names.txt`.
3. For an app: put its `.desktop` file in `data/usr/share/applications/` and list it in `files`.
4. Build. In DeviOS, `dvmake --only packages` in the source folder runs only the packages step; the self-build runs it last
   ([selfbuild.md](selfbuild.md)). It prints `dvmake: packages: N packages, M files` or the first problem.
5. To retire a package, remove its `.pkg`, its line in `names.txt` and its files from `data/` and the build. The next update removes it from every
   computer that has it (`pkg: remove <name> <version>`), and its app leaves the Start menu at once.

## How it works

### From recipe to manifest

`step packages` in [`build.dv`](../build.dv) runs last, after every file is built, and calls dvmake's built-in `packages pkg selfbuild/pkg
selfbuild/packages.txt`. For each `.pkg` it writes `selfbuild/pkg/<name>.json` and a line `<name> <kind> selfbuild/pkg/<name>.json` in the list:

```json
{
 "pkg_format": 1,
 "name": "data-ca",
 "version": null,
 "kind": "data",
 "summary": "Certificate authorities, for HTTPS",
 "section": "Data",
 "required": false,
 "default": true,
 "depends": [],
 "conflicts": [],
 "module": null,
 "app": null,
 "core": null,
 "patch": null,
 "files": [
  {"path": "/etc/ssl/certs/ca-certificates.crt", "size": 175530, "sha256": "002aea63f51dc0eba4df44b449b80010eba9a3552441ed863ac49e77a9f5b1f9", "mode": "0644"}
 ],
 "notes": []
}
```

A module package gets `"module": {"name": ..., "abi": KABI_HASH}`, an app `"app": {"id": ..., "desktop": "/usr/share/applications/<id>.desktop",
"exec": ...}`, the core `"core": {"abi": ..., "image": "/boot/kernel.bin", "patchable_from": null}`. A `@deployer` file has `"size": null, "sha256":
null, "from": "deployer"` until the feed's publisher fills it in.

### The feed

Whatever publishes a release on a feed has to do this with the manifests ([update-contract.md](update-contract.md)):

1. fills in the sizes and hashes of the `@deployer` files from the release's own file list, and leaves out a package that is left with no files;
2. checks that every manifest entry equals the release's entry for that path (size and SHA-256) and that no path is in two packages;
3. gives each package a version: the release number `rN` when its manifest changed, else the version it had;
4. writes each manifest to `files/<sha256>` and adds `"release": N, "pkg_format": 1, "packages": [{name, version, kind, manifest, size}]` to
   `latest.json`, which it signs.

**Trust is one signature:** the signature on `latest.json` covers each package's manifest hash, each manifest names its files' hashes, and each file
is checked before it is used. `latest.json` may be at most 4 MiB, a manifest at most 1 MiB. How a feed is served and signed is in
[updater.md](updater.md) and [update-contract.md](update-contract.md).

### On the computer

[`lib/pkg/pkg.c`](../lib/pkg/pkg.c) is the package manager. It runs in `dv-software` (the updater, [`user/software/`](../user/software/)) and in
Recovery. One run:

1. reads the release (`latest.json`, its signature checked) and its manifests;
2. makes the want set (above) and a plan: what to install, update, remove;
3. fetches each changed file from the feed's `files/<sha256>` and checks size and SHA-256;
4. keeps the old version of each package it changes in `/var/lib/dvpkg/previous/<name>/`;
5. applies the packages in the order of their kinds, with the hooks of each kind;
6. removes the files of packages that the release no longer has (a retired package), and of packages you removed;
7. writes `installed/`, `state.json` and `/var/lib/devios/update-files.txt`, and last `/etc/devios-release`.

A boot job (`/usr/share/devios/boot-jobs.d/NAME`) whose package is not installed is not started ([session.md](session.md)).

The log lines, for scripts and for reading the log:

```
pkg: install <name> <version> kind <kind>
pkg: update <name> <old> -> <new> kind <kind>
pkg: remove <name> <version>
pkg: rollback <name> <from> -> <to>
pkg: FAILED <name>: <reason>
update: applied <release> changed <n> removed <k> restart <no|pending|yes>
core: running r<N> (base r<B> patches <k>)
```

### Tree packages

A folder of thousands of files would make manifests too large and be counted again in every release. A **tree package** has one file instead: the
list of a whole folder below `/opt`, `/usr/share/devios/trees/<name>.tree` (as `files = /usr/share/devios/trees/<name>.tree=@deployer`). The list is
text, sorted by path, with tabs between the fields:

```
dvtree 1 /opt/<name>
f <sha256> <size> <mode> <mtime> <path>
l <path> <target>
```

`f` is a file and `l` a symbolic link, both relative to the folder; a link's target stays inside it. The feed has every file the list names as
`files/<sha256>`. After each run of the package manager, [`lib/pkg/trees.c`](../lib/pkg/trees.c) brings every installed list in that has changed: a
file already there with the right size and SHA-256 stays, any other is fetched, checked, given the list's mode and time and renamed into place, and
what the old list named and no list names any more is removed. `pkg install NAME` of an installed tree package reads every file again and repairs
what differs. `pkg remove` takes the folder with it; a tree package that leaves with an update leaves its files where they are. Recovery does not
handle trees.

## Limits

- `conflicts` is written but not acted on.
- `renamed` lines in `names.txt` are not used yet.
- Only 16 `depends` entries count; more are dropped silently.
- There is no "previous version" button in Software; `pkg rollback NAME` does it.
- Packages have no symbolic links (Alpine's files that need a link get a copy, see `alpinepkg.py`).
