# The update feed

An installed DeviOS updates itself from a feed: a folder on a web server with a signed list and the files. **DeviOS comes without one.** To use updates you run
your own feed; this file says what has to be in it.

## 0. Your own feed

1. Make a key pair, once. The private key stays with you and never goes into a repository or onto the server:

       openssl ecparam -name prime256v1 -genkey -noout -out update-signing-key.pem
       openssl ec -in update-signing-key.pem -pubout -out data/etc/devios/update-key.pem

   The second file goes into the image: it is `/etc/devios/update-key.pem` on the installed system.
2. Write `url=http://ADDRESS/updates/` into `/etc/devios/update.conf` (`data/etc/devios/update.conf` before the build).
3. Put the files of a build, their list `latest.json` (section 2) and its signature on the server:

       openssl dgst -sha256 -sign update-signing-key.pem -out latest.json.sig latest.json

Without a key in `/etc/devios/` DeviOS takes no update. The add-ons it was installed with work all the same.

## 1. What the server has

| URL                                | Content |
|------------------------------------|---------|
| `/updates/latest.json`             | the newest live build's manifest (section 2) |
| `/updates/latest.json.sig`         | its signature (section 3) |
| `/updates/builds/<id>.json`, `.sig`| an older build's manifest and signature (the last 10 are kept) |
| `/updates/builds/index.txt`        | optional: the builds the feed still has, newest first, one a line: `<id> <number> <built>`; lines that begin with `#` count for nothing. Not signed: only the ids are used, and each build is known by its own signed manifest. Without it an updater asks for the builds of its own history one by one (`builds/<id>.json.sha256`) |
| `/updates/files/<sha256>`          | a file's bytes, addressed by its SHA-256 (64 lowercase hex) |

Content is served with `Content-Length` and `Cache-Control: no-store`. An unknown path gets 404.

**Smaller downloads.** Optional extras; an updater that knows none of them works
exactly as before, and a new updater works against a feed without them:

| URL | Content |
|---|---|
| `/updates/latest.json.sha256` (and `builds/<id>.json.sha256`) | `<sha256 hex> <size>` of the manifest's bytes, made from it when asked |
| `/updates/latest.json.gz` (and `builds/<id>.json.gz`) | the manifest gzipped, made from it when asked |
| `/updates/files/<sha256>.gz` | the file gzipped; the manifest entry's `"gz": <size>` says it exists |
| `/updates/files/<new>.from-<old>` | a gzipped dvdelta (format: at the function that reads it in `kernel/update.c`) that turns the blob `<old>` into `<new>`; the entry's `"delta": [{"from": "<old>", "size": n}]` lists them (versions of the same path in the last 3 builds, only when under half the `.gz`) |

- A check fetches `<rel>.sha256` first; when it names the manifest it already holds it downloads nothing more
  (the copy is verified again); else `<rel>.gz`, else `<rel>`.
- A changed file goes by delta when the installed file's SHA-256 is one of its `from`s, else by `.gz`, else whole.
  The result counts only if its size and SHA-256 are the signed manifest's; any trouble falls back to the next way.
- Marker: `update: transferred <wire bytes> bytes for <file bytes> bytes of files (<d> by delta, <z> compressed, <w> whole)`.

## 2. The manifest (`latest.json`)

```json
{
  "format": 1,
  "build": "8b1e91d5c3",
  "commit": "a82eaa7", "branch": "main", "uncommitted": false,
  "built": "2026-12-10 10:49:31",
  "built_by": "bootstrap",
  "notes": ["...", "..."],
  "files": [
    {"path": "/boot/kernel.bin", "size": 987136, "sha256": "...", "kind": "kernel"},
    {"path": "/fonts/NotoSans-Regular.ttf", "size": 1, "sha256": "...", "kind": "data"}
  ],
  "src": {"size": 3686400, "sha256": "..."}
}
```

**The fields:**

- **build:** the same id that `/etc/devios-release` holds (`build=<id>`) and that the installed system logs as `boot: from disk build <id>`.
- **built_by:** who compiled the build: `pc`, or the id of the build that compiled it.
- **notes:** the commit subjects since the previous published build, newest first, at most 50.
- **files:** every file of the build, at the path it has on the installed system. Paths are
  absolute, sorted, and unique.
- **kind:** says how to apply the file:

| kind      | Files                                                         | How it is applied |
|-----------|---------------------------------------------------------------|-------------------|
| `kernel`  | `/boot/kernel.bin`                                            | the installer's update step (the drive's kernel region), then a restart |
| `boot`    | `/boot/mbr.bin`, `/boot/stage2-disk.bin`                      | the installer's update step (boot code, stage 2), then a restart |
| `release` | `/etc/devios-release`                                       | written last, after everything else succeeded |
| `program` | executables: `/bin/*`, `/usr/bin/*`, `/compiler/cc.bin`, `/loader_stub.bin`, other `*.bin` | replaced at once; a running copy keeps its old image |
| `data`    | everything else (fonts, pictures, sounds, CA store, web pages, ...) | replaced at once |

- **src:** `/usr/src/devios.tar` (the self-build contract's source tar, without `data/`), or `null` for a tree
  that doesn't build itself.

## 3. Trust

- **The signature.** `latest.json.sig` is the ECDSA P-256 signature, with SHA-256, of `latest.json`'s exact bytes.
  It is DER-encoded, as `openssl dgst -sha256 -sign` writes it.
- **The checks.**
  - The updater refuses a manifest whose signature does not verify.
  - It refuses any file whose size or SHA-256 differs from the manifest.
  - It refuses an older build than the installed one, unless asked explicitly (`--to <id>` or a rollback).

## 4. What the updater does

1. **Check.**
   - It fetches `latest.json` and its `.sig`, verifies them, and compares the build with `/etc/devios-release`.
   - In automatic mode (the default on an installed system) it checks at boot and every 2 minutes while the
     network is up. A new build shows a notification and a taskbar badge.
2. **Fetch.**
   - It downloads only the files whose SHA-256 differs from what is installed.
   - The installed list is `/var/lib/devios/update-files.txt`, written by the installer and kept current by the
     updater: one `<path> <size> <sha256>` line per file.
   - Downloads go to `/var/cache/devios-update/`, and each is checked against the manifest.
3. **Apply.**
   - `program` and `data` files: write a temporary file, then rename it over the old one.
   - Files the old list has and the new manifest lacks are removed, except under `/home` and
     `/etc/devios/update.conf`.
   - `boot` and `kernel` go through the installer's update routine. The previous ones are kept for
     `devios-update --rollback`.
   - Last, `/etc/devios-release` and the installed list are written.
4. **Restart**, only when the core or the boot code changed:
   - automatic mode shows "Restart to finish": a notification, the tray badge, and the Software Update app on
     its "Restart now" / "Later" prompt (`update: restart offered for <id>`), then waits. Idle time never
     restarts anything; after `update.idle_s` (300) without input it only logs that the restart waits;
   - "Later" (or an offer nobody answered) is offered again after `update.remind_s` (3600 s, one hour):
     `update: restart offered again for <id>`;
   - the restart itself, when the owner picks it ("Restart now", `devios-update --restart`), logs
     `update: restarting into <id>` and goes through `power_request(1)`: the shutdown sound plays to its end,
     then the machine reboots into the new build;
   - with no `boot` or `kernel` change nothing restarts, and apps that changed reopen with their new files.
5. **From source** (`devios-update --from-source`, or the app's "Build it here" button):
   - fetches `src`, checks it, and unpacks it into `/usr/src`;
   - runs `devios-rebuild --install`;
   - reports whether the local build came out byte-identical to the published one (`update: rebuilt <id> same`
     or `differs`).
## 5. What the log says

| When                    | Marker                                                                     |
|-------------------------|----------------------------------------------------------------------------|
| A check                 | `update: check <url> latest <id> installed <id>`                           |
| A new build is found    | `update: available <id> files <n> fetch <bytes>`                           |
| The files are fetched   | `update: fetched <n> files <bytes> bytes in <ms> ms`                       |
| The build is applied    | `update: applied <id> changed <n> removed <k> restart <yes\|no>`           |
| A restart is offered    | `update: restart offered for <id>` (`offered again` for a reminder)       |
| Restarting (owner's choice) | `update: restarting into <id>`                                         |
| A failure               | `update: FAILED <one-line reason>` (a bad signature is a failure, logged as such) |

## 6. Going back, the pause, the check of the files

The code: `user/software/sw_back.c`, `sw_hold.c`, `sw_check.c`; the hooks are in `update.c` and `pkg.c`. All of it is
in dv-software only: the kernel does not know it.

**The settings file** `/etc/devios/update.conf` has one more line, `pause=<UNIX time>`: until then the automatic mode
neither looks nor fetches nor installs; "Update now" works. More than 35 days ahead counts as no pause (a clock that
jumped). An updater up to Build 255 does not know the line.

`apps=now|wait` in the settings file, `now` when the line is missing;
Settings > Updates, "Restart apps right away after an update"). With `now`:
- a program that an update changed restarts right after its files are in, through dv-session (its windows come back where the
  session can restore them); a new dv-shell takes over even while dv-compositor waits for its open programs;
- a program with work that is not saved waits: the toolkit's `ui_app_set_unsaved(1)` (a file `/run/dv-unsaved/<pid>` with the
  app id; the Editor uses it), or a window title that begins with `*` or `●` or has `[modified]`. It is noted in
  `/var/lib/dvpkg/unsaved-wait.txt` and the daemon restarts it within 3 s of the work being saved or the window closed;
- dv-compositor under open programs: once nobody has touched the computer for `update.restart_idle_s` (120 s) and none of them
  has unsaved work, they close (the session's normal quit), the new compositor takes over, and they open again;
- no notice "Updated to Build N" and no Software window after an update; a whole-computer restart waits quietly for its quiet
  time, as before (the countdown notice stays). With "Restart by itself" off, the asking window still opens.
`wait` is the way before it. Markers: `update: restarted <n> programs (<m> waited for unsaved work)`, `update: restarted <n>
programs after the work was saved (<k> still wait)`; no names of documents.

**The restart by itself** (`restart=auto`). An update that waits for a restart gets it when nobody has touched the
computer for `update.restart_idle_s` (120 s), nothing runs that it would cut off, and a notice was on the screen for
60 s after that. Any input, "Not now" or something that begins calls it off until the next quiet time. What counts as
running, and what does not, is at the head of `sw_hold.c`.

**The server is away** (nobody answers): the state in the status stays what it was. `/var/lib/dvpkg/away.txt` has
since when; the log, the command's words and its exit code are as before. A server that answers nonsense is a failure.

**The amounts** are bytes over the network: a file that comes as a delta or compressed counts with that size, one that
is on this computer already with 0. `history.txt` has what really came for an update (both parts of it, when the
updater went first and was a new one already).

**Going back** (`devios-update --to ID`, `sw_build_go`, and "Go back", which is `--to` the kept build) is an install of
that build's signed manifest with these differences:
- the updater's own program is the very last file; it is all or nothing: a part that does not go in brings back
  everything;
- over another core nothing that runs is started again, the updater's daemon neither (up to Build 255 it would forget
  that a restart waits): all of it comes with the restart, and the core gets one try in its slot like any new one. If
  that fails, the build that was left comes back whole;
- when the core that goes in is the one that runs (a newer one waited for its first start), that one is taken back and
  no restart is needed;
- builds before release 185 are refused, unless this computer keeps the build; so is every build with
  another core while a new core waits for its first start;
- afterwards the automatic mode leaves alone every build up to the one that was the newest then:
  `/var/lib/dvpkg/stay.txt` (`at=` the build gone to, `built=` the date up to which), and `/var/lib/devios/update-skip`
  with that newest build's id for an older updater. "Update now" goes there all the same;
- a part that the owner had added and that the older build does not have is noted in `/var/lib/dvpkg/again.txt` and
  comes back with the next build that has it. `/home`, changed settings in `/etc` and the Catalog's programs stay.

**A core that did not start:** the kernel says `try-failed <id>`, and the updater takes that build back only if the slots
block says the same (state failed, that id). A core that came by a restart without a power-off repeats what the last real
start said (`bootslot_init`): up to Build 255, after one core that failed, the next good one was taken back too.

**The journal** `/var/lib/dvpkg/apply/` (`state`, `release.json`, `.sig`) is there from the moment that all files of a
release are here until all of it is written. A start that finds it finishes that run first, without the network if it
can; after three tries everything goes back as it was. Nothing else is installed meanwhile.

**The check** compares every file of the installed build with its signed list, in a process of its own
(`dv-software --files 0|1`) that rests longer than it works; `check.txt` has how far it is. Files below `/etc` with
something in them are the owner's, not damage. The repair takes a good copy from this computer if there is one, else it
fetches that one file; one that the server does not have any more keeps no other away, and the words say how many are
still broken (exit code 1).

**While it works** `devios-update --status` has a line `Now:         <what> (<n>% of all)`: one bar for the whole run,
download, unpacking and installing, and it never goes back.

New markers:

| When | Marker |
|---|---|
| Going back begins | `update: going back to <id> from <id> (the newest is <id>)` |
| Afterwards | `update: the owner chose <id>: the automatic mode leaves everything up to <id>` |
| A stopped run | `update: the run into <id> was stopped (step <n>): finishing it, try <n>`, then `... is finished` or `... could not be finished: build <id> is back` |
| The restart waits | `update: the restart into <id> waits: <what>` (once for each reason) |
| The notice | `update: nobody is here and nothing runs: restarting into <id> in 60 s`, `update: the restart by itself is called off: <why>` |
| The pause | `update: automatic updates pause until <date>`, `... go on`, `update: the pause is over` |
| The check | `software: files checked <n> of build <id>: damaged <n> mended <n>` |
