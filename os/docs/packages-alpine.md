# Programs from Alpine's catalog

DeviOS can install the programs of Alpine Linux, about 28,000 packages for 64-bit PCs, while it runs and without a restart. They are ordinary Linux
programs built against musl, and they run on DeviOS's Linux layer ([linux-programs.md](linux-programs.md)). This document says how to use the
catalog, how DeviOS checks what it fetches, where the files go, and how the code is laid out.

DeviOS's own packages are a different thing ([packages.md](packages.md)); Software shows both in one list.

## Using it

**In Software:** the Programs page searches names and descriptions. A row shows the version, the size and a line about the program. Install,
Update and Remove say first what else comes or goes and how much is downloaded. Well-known programs have a name and description of their own
([`user/software/sw_names.c`](../user/software/sw_names.c)).

**In the Terminal:**

| Command | What it does |
|---|---|
| `apk update` | fetches the catalog (Alpine's signed indexes) |
| `apk search TEXT...` | packages whose name or description has every TEXT |
| `apk info NAME` | version, sizes, what it needs |
| `apk add NAME...` | installs them with what they need, live |
| `apk del NAME...` | removes them, with what nothing else needs any more |
| `apk upgrade` | every installed package to the catalog's version |
| `apk upgrade NAME...` | only these, with what they need |
| `apk news` | what the daily look found: programs with a newer version |
| `apk fix` | finishes a change that was cut off, and adds what is wanted and missing |
| `apk add\|del\|upgrade\|fix --simulate ...` | only says what would change |
| `apk list` | the installed packages |

`apk --ask add|del|up NAME` and `apk --cancel NAME` put a change in Software's queue or take it out (the page does the same); `apk --runs` says what
the queue does now.

What you asked for is kept in `/etc/apk/world`. A dependency that nothing needs any more goes with the last package that needed it.

A DeviOS package can bring Alpine programs with it: `depends = apk:NAME` in its `.pkg` puts NAME into `/etc/apk/world` when the package is installed.
That is how `pkg-unix-tools` brings tar, gzip, less, ssh and the rest ([unix-tools.md](unix-tools.md)), and `app-jellyfin` brings Jellyfin.

### Where it fetches from

`/etc/apk/repositories` lists the repositories, one URL per line, each ending in the repository's name:

```
http://dl-cdn.alpinelinux.org/alpine/v3.25/main
http://dl-cdn.alpinelinux.org/alpine/v3.25/community
```

- `http://` downloads are streamed to the drive and go on where they stopped after a broken connection. `https://` works too, but each package is
  fetched whole into memory.
- **Without that file** DeviOS asks the host of its own update feed, at `<feed host>/alpine/<release>/main` and `.../community`. `<release>` is the
  Alpine release that DeviOS's own Alpine libraries (the package `alpine-base`) come from, v3.25 today; `latest-stable` when there is none. A feed
  server that passes those paths through to an Alpine mirror is enough: DeviOS trusts nothing from it and checks every byte (below).
- Programs of another Alpine release would be built against other library versions than the ones DeviOS has. Stay with the release `alpine-base`
  names.

### Settings

| Setting (a line in `/etc/devios/cmdline`) | Default | Effect |
|---|---|---|
| `software.look_s=` | 180 | seconds after the start before the first daily look for newer versions |
| `software.fix_mb=` | 64 | when DeviOS's own files change, programs may need other libraries; up to this many MB are fetched by themselves, more is only told (0: nothing) |

The daily look runs only when you have added programs, automatic updates are on and not paused, and the network is quiet.

## Trust: what is checked

Nothing from the network is trusted until it is checked against Alpine's keys.

- **Keys:** `/etc/apk/keys/*.rsa.pub` (package `data-apk-keys`): Alpine's three x86_64 keys, `4a6a0840`, `5261cecb` and `6165ee59`, as Alpine
  publishes them. They are kept as `/etc/apk/keys/<id>.rsa.pub` because DeviOS's disk file list allows at most 63 bytes a path; a key answers to its
  own name or to the end of the signer's name after a `-`, and the RSA check is what decides.
- **The index:** `APKINDEX.tar.gz` is two gzip members. The first is a tar (maybe after a PAX header, without end blocks) holding
  `.SIGN.RSA.<key>` (PKCS#1 v1.5 over the SHA-1 of the second member's compressed bytes) or `.SIGN.RSA256.<key>` (SHA-256). The second holds
  `DESCRIPTION` and `APKINDEX`. An index is used only when a known key verifies it; otherwise the old one stays and the reason is shown. A newer
  index is never replaced by an older one. An index in apk v3's ADB format is refused with a clear message.
- **A package:** an `.apk` is three gzip members: signature, control (`.PKGINFO` and the scripts), data. The index's `C:Q1<base64>` is the SHA-1
  of the control member's compressed bytes, and `.PKGINFO`'s `datahash` is the SHA-256 of the data member. Both must match before a single file is
  unpacked, and the package's own signature is checked when its key is known.

## Which packages come

The catalog's fields used: `P V A S I T U L o t D p i k C`. Dependencies use apk's own syntax: `name`, `name<op>version` with `= >= <= > < ~`,
`!name` (a conflict), and provides such as `so:libfoo.so.1`, `cmd:less`, `pc:glib-2.0` and `/path`, each with an optional `=version`. Versions
compare by apk's rules: numbers, a letter, the suffixes `_alpha _beta _pre _rc` (before the release) and `_cvs _svn _git _hg _p` (after), then
`-rN`.

For each dependency DeviOS takes an installed package first, then the provider with the highest `k:` priority, then the newest version. A package
whose `i:` (install_if) conditions all hold is added. A conflict stops the plan and names both packages. A program that moves to a newer version
takes along what it needs; nothing goes to a lower version; an old library stays beside the new one (`installed/<name>@<version>`) while a program
still needs it.

`/etc/apk/devios-with` has `WHEN ALSO` lines: when WHEN is in a change, ALSO comes too (fontconfig brings the Adwaita fonts).

### What DeviOS provides itself

These names count as installed and are never fetched, because DeviOS has its own ([`lib/pkg/apk.c`](../lib/pkg/apk.c) has the list built in;
`/etc/apk/devios-provides`, from `data-apk-keys`, can add to it):

| Names | DeviOS's own |
|---|---|
| `busybox`, `busybox-binsh`, `busybox-openrc`, `busybox-mdev-openrc`, `busybox-suid`, `/bin/sh`, `cmd:sh` | the shell and the commands |
| `alpine-baselayout`, `alpine-baselayout-data`, `alpine-release`, `alpine-keys`, `apk-tools` | the root's layout, the keys and the package manager |
| `ca-certificates`, `ca-certificates-bundle` | the certificate authorities (`data-ca`) |
| `openrc`, `ifupdown-ng` | DeviOS's own services and network |
| `musl-dev` | DeviOS's own musl and its headers |
| `bash`, `cmd:bash`, `/bin/bash`, `git`, `cmd:git` | DeviOS's `base-shell` and `git` packages |

Alpine's `musl` itself is installed from Alpine (`/lib/ld-musl-x86_64.so.1`), so Alpine's programs get exactly the loader they were linked against.
**Python** is side by side: Alpine's python3 installs as `/usr/bin/python3.14` and `/usr/lib/python3.14` beside DeviOS's own `python3`, and only its
clashing names (`/usr/bin/python3`, `python3-config`, `pip3`) are skipped.

## Where the files go

Alpine's paths go into DeviOS's root, with no prefix, because Alpine's programs name their paths (`/lib/ld-musl-x86_64.so.1`, `/usr/lib`,
`/usr/share`, `/etc/fonts`):

- **DeviOS's files always win.** DeviOS's files are the ones in `/var/lib/devios/update-files.txt`; without that list nothing is installed or
  removed. An apk file at such a path is skipped, the package still installs, and its record lists what it skipped, so removing it never touches
  DeviOS's file. Folders, and files whose bytes are the same, are shared.
- **Commands DeviOS has too** (a file in `/usr/bin`, `/usr/sbin` or `/sbin` whose path or name DeviOS has) go to `/usr/alpine/bin/NAME`, which is
  not on PATH. The log says `apk: DeviOS's /usr/bin/od stays; coreutils 9.11-r3's is /usr/alpine/bin/od`. Run `PATH=/usr/alpine/bin:$PATH` in a
  shell to have GNU's first there.
- `/bin` is a link to `/usr/bin` on DeviOS, so an apk's `/bin/x` lands in `/usr/bin/x`.
- **Your `/etc` stays.** A changed file in `/etc` is kept, and the package's new copy comes beside it as `<file>.apk-new` when it differs. A file no
  package owns is moved to `<file>.apk-save`, not overwritten. `/home` is never touched.
- **No package scripts run** (`.pre-install`, `.post-install`, `.trigger` ...): they need Alpine's busybox. Each is logged
  (`apk: script <name> <script> not run`). The two lists many programs need are made by DeviOS itself after each change
  ([`lib/pkg/apk_after.c`](../lib/pkg/apk_after.c)): GLib's compiled settings schemas and the MIME database, both into `/usr/local/share`, where
  programs look first.
- A `.desktop` file in `/usr/share/applications/` puts the program in the Start menu at once.

## How a change goes onto the drive

A change is put in place as a whole or not at all ([`lib/pkg/apk_put.c`](../lib/pkg/apk_put.c)):

1. **Room:** every download and every unpacked file must fit before the first byte is fetched.
2. **Fetch** each package into the cache; a broken download goes on where it stopped.
3. **Check** each against the signed index, and its files against the signed SHA-256, all before anything is unpacked.
4. **Unpack** into `/var/lib/dvpkg/alpine/stage`, on the same file system. Until here nothing outside that folder has changed: a failure, Cancel, a
   full drive or a power cut leaves everything as it was.
5. **Journal:** every rename, every file that goes, the records and `/etc/apk/world`, in order, written whole and synced as
   `/var/lib/dvpkg/alpine/journal`. From now on the change is finished, whatever happens.
6. **In place:** the journal's lines one by one (each can be done twice), synced; then the journal goes. A cut here is finished by the next start of
   Software's worker or the next `apk`.

So there is the old program or the new one, never half of each, and a program that runs keeps the files it has open.

When DeviOS's own files change with an update, the worker looks whether the installed programs still have what they used of DeviOS (`apk_rebase`)
and fetches what is missing, up to `software.fix_mb`.

## The code

| File | What it does |
|---|---|
| [`lib/pkg/apk_fmt.c`](../lib/pkg/apk_fmt.c) | gzip members, tar with PAX, the index and `.PKGINFO`, version comparison, signature checks |
| [`lib/pkg/apk.c`](../lib/pkg/apk.c) | the catalog, the repositories, which packages a change needs, the `apk` command |
| [`lib/pkg/apk_put.c`](../lib/pkg/apk_put.c) | fetch, check, stage, journal, put in place |
| [`lib/pkg/apk_after.c`](../lib/pkg/apk_after.c) | the schemas and MIME lists after a change |
| [`lib/pkg/apk_want.c`](../lib/pkg/apk_want.c) | a DeviOS package's `apk:NAME` (also in Recovery) |
| [`user/software/sw_progs.c`](../user/software/sw_progs.c) | the queue, the worker, the daily look, the notice |
| [`user/software/sw_pg_programs.c`](../user/software/sw_pg_programs.c) | the Programs page |
| [`user/software/sw_names.c`](../user/software/sw_names.c) | names and one-line descriptions of well-known programs |

All of it runs in ring 3, in `dv-software`. The queue is `/var/lib/dvpkg/progs/queue/<name>`, one file per program, done by
`dv-software apk --worker`, which Software's daemon starts.

Files on the drive:

| Path | What |
|---|---|
| `/var/lib/dvpkg/alpine/<repo>.tar.gz` | each index as fetched, checked again when it is loaded |
| `/var/lib/dvpkg/alpine/installed/<name>` | apk's own installed-database record for each package (`P V ... D p i r`, then `F:` folders and `R:` files with `Z:Q1` SHA-1), plus `X:` lines for paths DeviOS owns that it skipped |
| `/var/lib/dvpkg/alpine/stage`, `journal` | a change in progress (above) |
| `/etc/apk/world` | what you asked for |

Log lines: `apk: index <repo> <version> <n> packages key <key>`, `apk: add <name> <version>`, `apk: upgrade <name> <old> -> <new>`,
`apk: del <name> <version>`, `apk: kept DeviOS's <path> (<name> <version> skips it)`, `apk: script <name> <script> not run`, `apk: FAILED <reason>`.

## Limits

- Only Alpine's `x86_64` packages, and only an index in the v2 format.
- Package scripts never run. A program that needs its script to have run (a user to be created, a cache to be built) may need that done by hand.
- Programs run on DeviOS's Linux layer, which is not Linux: some do not run yet ([linux-programs.md](linux-programs.md), [unix-tools.md](unix-tools.md)).
- An `https://` repository fetches each package whole into memory; use `http://` for large packages (the checks are the same).
