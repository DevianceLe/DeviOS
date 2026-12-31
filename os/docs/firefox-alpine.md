# Firefox and Telegram from Alpine

Mozilla Firefox and Telegram Desktop run on DeviOS as Alpine Linux builds: musl programs, dynamically linked, run by the [Linux layer](linux-programs.md).
This document is for people who install them and for developers who want to know how Alpine's files become DeviOS packages.

There are two ways to get them:

| Way | Command | Where the files come from |
|---|---|---|
| DeviOS packages | `pkg install app-firefox`, `pkg install app-telegram` (or Software > Programs) | your update feed carries Alpine's files, listed by SHA-256 in the repository |
| Alpine's catalog | `apk add firefox`, `apk add telegram-desktop` | Alpine's repositories, checked against Alpine's signatures ([packages-alpine.md](packages-alpine.md)) |

The DeviOS packages add a Start menu entry and DeviOS's own Firefox settings; they update with DeviOS. `apk` installs whatever version Alpine's catalog has
and updates it with the other Alpine programs.

## Using it

After installing, Start menu > **Firefox** or **Telegram**. Firefox can be your default browser: Settings > Programs > **Default browser**
([settings-list.md](settings-list.md)). With no choice made, web links go to Chrome first, then Firefox.

Firefox and Telegram are not fenced: like DeviOS's own programs they run with your account's full rights.

### DeviOS's Firefox settings

`app-firefox` adds `/usr/lib/firefox/defaults/pref/devios.js`
([`data/usr/lib/firefox/defaults/pref/devios.js`](../data/usr/lib/firefox/defaults/pref/devios.js)):

| Setting | Why |
|---|---|
| `widget.wayland.vsync.enabled` false | Firefox paces frames with its own 60 Hz timer instead of the compositor's frame callbacks: smoother video |
| `media.cubeb.backend` `alsa` | sound through ALSA (DeviOS's `/dev/snd` and `/etc/asound.conf`) |
| `browser.tabs.inTitlebar` 0 | one title bar: DeviOS's window frame, with Firefox's tab strip below it |
| `media.cubeb_latency_playback_ms` 200 | 200 ms of sound queued for the card, so a short pause of the processors is not heard; Firefox counts the delay into its clock, so picture and sound stay together |

## The packages

[`tools/alpine/alpinepkg.py`](../tools/alpine/alpinepkg.py) makes DeviOS packages from Alpine's verified `.apk` files (Alpine v3.25, main and community, x86_64):

| Package | Kind | What |
|---|---|---|
| [`alpine-base`](../pkg/alpine-base.pkg) | lib | every package of the apps' dependency closure except the apps themselves: musl, GTK, Qt 6, Mesa (software rendering), ffmpeg, GLib, fonts and more |
| [`app-firefox`](../pkg/app-firefox.pkg) | app | Alpine's `firefox` (its files in `/usr/lib/firefox`), the Start menu entry, Open Sans and Adwaita fonts (Alpine's Firefox depends on no font) |
| [`app-telegram`](../pkg/app-telegram.pkg) | app | Alpine's `telegram-desktop` (`/usr/bin/Telegram`), the Start menu entry |

Neither package is installed by default.

**Where Alpine's files come from.** In a package list a file written as `@deployer` is not built by DeviOS: whoever publishes the update feed adds it
([packages.md](packages.md)). [`pkg/alpine-files.txt`](../pkg/alpine-files.txt) lists each such file with its path on the disk, size, SHA-256, mode and the
`.apk` it came from. The feed publisher takes the bytes from Alpine's packages after checking them:

1. [`tools/alpine/apkverify.py`](../tools/alpine/apkverify.py) checks a mirror of Alpine's indexes and packages against Alpine's published keys.
2. [`tools/alpine/apkclosure.py`](../tools/alpine/apkclosure.py) works out each app's dependency closure, following `D:` (depends), `p:` (provides, with
   `provider_priority`) and `i:` (install_if).
3. `alpinepkg.py` writes the package lists and `alpine-files.txt`.

DeviOS's updater then checks every file against the feed's signed list before it installs it ([update-contract.md](update-contract.md)). None of Alpine's
files are in the repository.

When Alpine's stable release lags behind a Firefox security release, `firefox` and `nss` can be taken from Alpine's edge branch, which is signed by the
same keys. The new files replace the old ones only when every library and symbol they need is there.

### Install layout

- Alpine's files go to Alpine's own paths: `/lib/ld-musl-x86_64.so.1` (musl's loader and C library), `/usr/lib`, `/usr/share`, `/etc`, and
  `/usr/lib/firefox`. Alpine's programs have these paths compiled in, so they cannot move under a prefix.
- **DeviOS's package format has no symbolic links.** A link becomes a copy only where it is needed: a library name some program asks for (`DT_NEEDED`)
  or is (`DT_SONAME`), or a small non-library file. Development names are left out, and a real library file is dropped when a kept link carries its bytes.
  No library is installed twice.
- **DeviOS wins.** Any path DeviOS itself ships is left out, and so are the packages DeviOS provides itself (busybox, `/bin/sh`, the base layout, apk,
  the CA certificates, OpenRC).
- Big files are streamed by the updater, never held whole in memory: `libxul.so` alone is about 190 MB, and Firefox is about 280 MB installed.
- A program file of a package (an ELF file with `PT_INTERP`, an `ET_EXEC` file, or a `#!` script) gets mode 0755 wherever it lies
  ([`lib/pkg/pkg.c`](../lib/pkg/pkg.c)).
- Install scripts and triggers are not run. What matters of them is done by DeviOS: `alpine-base` ships GLib's compiled settings schemas
  (`gschemas.compiled`), the output of Alpine's GLib trigger.

## What the Linux layer does for them

These are all generic Linux interfaces; nothing is special to Firefox:

- **`PT_INTERP`**: the interpreter (`ET_DYN`) is mapped next to the program ([`kernel/addons/linux/elf.c`](../kernel/addons/linux/elf.c)). PIE programs
  load at `0x555555554000`.
- **The auxiliary vector** carries `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_BASE`, `AT_ENTRY`, `AT_PAGESZ`, `AT_RANDOM`, `AT_HWCAP`, `AT_SECURE`, `AT_EXECFN`
  and more.
- **File mmap**: `MAP_PRIVATE`, `PROT_EXEC`, at an offset, and `MAP_FIXED` over a reservation; `mprotect` and partial `munmap`. musl's loader maps the
  whole span, then each segment with `MAP_FIXED`, then protects the gaps `PROT_NONE` and maps the BSS anonymously.
- **Threads and processes**: the mmap race between threads fixed, the full `/proc/self/maps`, exec of `/proc/self/exe`, reopening `/proc/self/fd/N`,
  `statx`, `close_range`; `waitid` keeps `WNOWAIT` (Qt's forkfd peeks at a dead child that way; Telegram hung before its first window without it).
- `mkdir` of an existing path returns `EEXIST`, so busybox's `mkdir -p` works.

## One Firefox: links go to the running one

On Linux a second `firefox URL` hands the address to the running Firefox through its "remote", which in Alpine's Firefox is D-Bus only
(`org.mozilla.firefox.<profile>`); DeviOS has no session bus. So every link a program opened (dv-session's `open`, the shell's web tiles, the
toolkit's `ui_open_url`, a fenced app's link) and every click on Firefox in the Start menu started another Firefox on the same profile, and the two
wrote the same cookie database. (With real file locks, [locks.md](locks.md), the second would now say "Firefox is already running".) What DeviOS does:

- Alpine's Firefox takes unsigned add-ons from its own folder (`MOZ_UNSIGNED_APP_SCOPE`, and vendor.js keeps that scope enabled). The add-on
  **"DeviOS links"** (a folder in `/usr/lib/firefox/browser/extensions/` named by the add-on's id, `devios-open` at `devios.org`: manifest.json, background.js) starts its native messaging host
  `devios_open` (`/usr/lib/mozilla/native-messaging-hosts/devios_open.json`), which is **dv-firefox-open**, a command of dv-session. It listens on
  `/run/user/0/devios-firefox-<hash of HOME>` for as long as that Firefox runs.
- dv-session, for an app with `X-DeviOS-OpenVia=firefox` (firefox.desktop):
  - a web address (http, https; 4000 characters at most, no control characters) goes to that socket: the add-on opens a tab in the last window used (a
    window if there is none) and dv-session raises Firefox's window. It never waits: a socket nobody takes at once is "no";
  - Firefox runs for this account but took nothing: its window comes up and a notification says why ("is starting: open the link again in a
    moment" in its first 30 s; else "close Firefox and open the link again": a Firefox started before the add-on came). A file (not a web
    address): "Open the file from its menu";
  - a click in the Start menu while it runs raises its window (`X-DeviOS-Instance=single`): never a second Firefox;
  - nothing of the account runs: started as before, with the address.
- `extensions.startupScanScopes` 4 (`browser/defaults/preferences/devios-open.js`) makes Firefox look at its own folder at every start: without it a
  profile from before the add-on does not see it until Firefox itself is updated.
- The add-on's files are in app-firefox, the host in pkg-session: a new firefox.desktop with an old dv-session would raise the window and drop the link.

Not done: a link clicked while Firefox is still starting is not kept for it (click again); a Firefox started from a Terminal by hand is reached by
links but its window is not raised; when Firefox ends by a signal the host's socket file stays in /run/user/0 (harmless: the next host replaces it).

## Limits and known problems

- **Drawing:** Mesa in `alpine-base` draws with llvmpipe on the processor, unless a graphics card offers `/dev/dri` ([gpu-unified.md](gpu-unified.md)).
- **Telegram** draws its own title bar inside DeviOS's frame. It has shown an occasional crash (an invalid-instruction trap in one thread) before its first
  window; starting it again helps.
- **Flare**, an unofficial Signal client in Alpine, opens its window but stops with "Backend error": it needs a D-Bus session bus and a Secret Service,
  which DeviOS does not have. Signal's own app works instead: [signal.md](signal.md).
- The packages follow Alpine v3.25. A newer Alpine release means making the packages again with `alpinepkg.py`.
