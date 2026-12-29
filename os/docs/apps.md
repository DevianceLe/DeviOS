# Apps from elsewhere

DeviOS has its own programs (Files, Editor, Terminal, Settings and more: [programs.md](programs.md)). This guide is about the other ones: well-known apps
that DeviOS does not make, such as Firefox, Google Chrome, Discord or Signal, and how you install them. They run on the [Linux layer](linux-programs.md),
which runs programs built for 64-bit Linux.

**The repository holds recipes, not programs.** None of these apps are in DeviOS's source. A package holds DeviOS's own part (a Start menu entry, a small
starter, settings) and says where the app comes from. The app itself is fetched from its official source when you install it or start it the first time,
and checked before anything is used: by its maker's signature, by a SHA-256 fixed in the code, or by Alpine's signatures.

## What there is

| App | Package | Where it comes from | Fenced | Details |
|---|---|---|---|---|
| Firefox | `app-firefox`, or `apk add firefox` | Alpine Linux | no | [firefox-alpine.md](firefox-alpine.md) |
| Telegram | `app-telegram`, or `apk add telegram-desktop` | Alpine Linux | no | [firefox-alpine.md](firefox-alpine.md) |
| Prism Launcher (Minecraft) | `app-prismlauncher` (with Java 21 and 25) | Alpine Linux | no | |
| Unix tools (tar, xz, awk, jq, ssh, rsync and more) | `pkg-unix-tools` | Alpine Linux | no | [unix-tools.md](unix-tools.md) |
| any other Alpine package | `apk add NAME`, or Software > Programs | Alpine Linux | no | [packages-alpine.md](packages-alpine.md) |
| Google Chrome | `app-chrome` | Google's Debian repository, at the first start | yes | [chrome.md](chrome.md) |
| Discord | `app-discord` | Discord's own installer, at the first start | yes | [discord.md](discord.md) |
| Signal | `app-signal` (on request) | Signal's Debian repository, at the first start | yes | [signal.md](signal.md) |
| Jellyfin (media server) | `app-jellyfin` | Alpine Linux, when the package is installed | no | [jellyfin.md](jellyfin.md) |
| Windscribe (VPN, config files) | `app-windscribe` | DeviOS's own window; WireGuard and OpenVPN from Alpine | no | [vpn.md](vpn.md) |
| Windscribe's own app | `app-windscribe-gui` (on request) | Windscribe's GitHub release, at the first start | no | [vpn.md](vpn.md) |
| WireGuard, OpenVPN by hand | none: `apk add wireguard-tools wireguard-go` or `openvpn` | Alpine Linux | no | [vpn.md](vpn.md) |

None of them are installed by default except the Unix tools.

## Installing

**With Software:** open Software > **Programs**. One list holds DeviOS's own packages and the programs of Alpine's catalog, with a search field. A row says
what a program is, its version and size, and has one button (Install, Update or Remove). Opening a row says where the program comes from and what comes
with it.

**With a Terminal:**

```
pkg install app-chrome          # a DeviOS package
pkg remove app-chrome
apk add firefox                 # a program from Alpine's catalog, with what it needs
apk del firefox
apk search TEXT
```

`pkg` installs DeviOS packages ([packages.md](packages.md)); `apk` installs Alpine packages ([packages-alpine.md](packages-alpine.md)). Both install while
the computer runs; nothing needs a restart.

**On request:** packages in the section "On request" (Signal, Windscribe's own app) are listed in Software only on computers whose
`/etc/devios/offers` has a line with the package's name. `pkg install NAME` works on any computer:

```
echo app-signal >> /etc/devios/offers
```

**Alpine's catalog** comes through your update feed's server by default. Without a feed, write Alpine's mirror addresses into `/etc/apk/repositories`, one
repository per line, for example `https://dl-cdn.alpinelinux.org/alpine/v3.25/main` and `.../community`. Details: [packages-alpine.md](packages-alpine.md).

## The default browser

Settings > Programs > **Default browser** lists the installed browsers (programs whose Start menu entry says `WebBrowser`, or that open `https` links or
HTML files): today Google Chrome and Firefox. The one web links open in says "Default"; the others have "Make default". With none installed, a button
leads to Software.

The choice is your account's own (`browser=` in the account's `desktop.conf`). Links from Linux programs (`xdg-open`, `dv-open`), the Terminal, the
desktop's web icons and `.html` files from every DeviOS program all follow it. If the chosen browser is removed, links go to the next one: Chrome, then
Firefox, then DeviOS's own Browser. More: [settings-list.md](settings-list.md).

## How the recipes check what they fetch

There are three ways an outside app reaches your computer:

1. **From its maker, at the first start.** Chrome, Signal, Discord and Windscribe's own app have a starter that fetches the maker's Linux package from the
   maker's own server.
   - Chrome and Signal come from the maker's signed Debian repository, as apt would fetch them: the maker's OpenPGP signature on the repository's
     `Release`, then the SHA-256 of the package list, then the SHA-256 of the package. The makers' public keys are built into the starters.
   - Discord's installer and Windscribe's package are fixed in the code by size and SHA-256; any other file is refused.
   - The package's install scripts never run; only its files are unpacked (by DeviOS's own `dvtar`).
   - Chrome and Signal keep themselves up to date the same way, once a day at most, and never go back to an older version.
2. **From Alpine's catalog.** `apk`, Software and packages that name `apk:NAME` in their dependencies (Jellyfin, Windscribe, the Unix tools) fetch from
   Alpine's repositories. Alpine's indexes are checked against Alpine's published keys, which DeviOS carries, and each package against the index before a
   file is written.
3. **Through your update feed.** Some DeviOS packages (Firefox, Telegram, Prism Launcher, and the shared libraries `alpine-base` and `lib-debian`) list
   Alpine's or Debian's files by SHA-256 in [`pkg/alpine-files.txt`](../pkg/alpine-files.txt), taken from those projects' signed archives. Whoever
   publishes the update feed adds the files, and DeviOS's updater checks each one against the feed's signed list ([update-contract.md](update-contract.md)).

Where each file comes from, with versions and hashes: [chrome-files.md](chrome-files.md), [discord-files.md](discord-files.md), and the sections on Signal's
and Windscribe's packages in [signal.md](signal.md) and [vpn.md](vpn.md).

## Shared parts

| Package | What | Used by |
|---|---|---|
| `alpine-base` | Alpine's libraries and data (musl, GTK, Qt, Mesa, ffmpeg, fonts) | Firefox, Telegram, Prism Launcher |
| `lib-debian` | Debian's C library (glibc), the libraries glibc apps need, fonts, GTK's schemas, keyboard data; and [`/etc/devios/loaders`](../data/etc/devios/loaders), which gives the programs in those apps' folders Debian's loader | Chrome, Discord, Signal, Windscribe's own app |

Alpine's programs use musl's loader `/lib/ld-musl-x86_64.so.1`; the glibc apps get Debian's `ld-linux-x86-64.so.2` only in their own folders. The two sit
side by side without colliding.

## The fence

Everything in DeviOS runs with full rights. The big browser-based apps (Chrome, Discord, Signal) are Electron or Chromium programs whose own sandbox cannot
run on the Linux layer, so they run behind DeviOS's **fence** instead ([fence.md](fence.md)): they see their own profile folder, your Downloads and their
cache, reach the internet but not your home network, draw their own windows, and play and record sound. They cannot see the rest of your home, the
system's files, other programs or the screen (except after you pick a screen to share). What the fence refused is written to a `fence-report.txt` in the
app's cache folder.

Firefox, Telegram and the other Alpine programs are not fenced. The VPN apps cannot be: making network interfaces and changing routes is exactly what the
fence forbids.

## What works and what does not

| | Works | Does not (yet) |
|---|---|---|
| all | windows on DeviOS's desktop, sound, the display scale, dark mode for Chrome and Discord | the graphics card: everything is drawn by the processor |
| Firefox | browsing, video and sound | |
| Chrome | browsing, video, sound | uploads only from Downloads; video calls unreliable; no HTTP cache; printing only to PDF |
| Discord | chat, sound, the camera, picking a screen to share | a real call with another person not tried yet; one sound output and input |
| Signal | fetching and checking Signal | desktop notifications, links back into Signal; calls not tried |
| Telegram | its window opens on the desktop | an occasional crash before the first window; its own title bar inside DeviOS's frame |
| Jellyfin | the server and its web page (tried with a small test library) | hardware transcoding; instant pick-up of new files |
| VPN | WireGuard and OpenVPN, kill switch, addresses left out of the tunnel | IPv6 through the tunnel; split tunnelling by app |

Things these apps need from a desktop that DeviOS does not have: a D-Bus session bus, a keyring (saved passwords and secrets are kept in the app's profile,
obscured but not encrypted), desktop notifications, and XDG autostart.

## Adding a recipe

For developers. Pick the simplest way that fits:

- **An Alpine program:** a package with `depends = ... apk:NAME` and a Start menu entry, like [`pkg/app-jellyfin.pkg`](../pkg/app-jellyfin.pkg). Or, for a
  package whose files go through the feed, [`tools/alpine/alpinepkg.py`](../tools/alpine/alpinepkg.py) as for Firefox ([firefox-alpine.md](firefox-alpine.md)).
- **A maker's Debian repository:** a starter like `dv-chrome` ([`user/chrome/`](../user/chrome/)): the repository's address, the maker's key (written by
  [`tools/chrome/mkkeys.py`](../tools/chrome/mkkeys.py)), a folder for the versions, a line in `/etc/devios/loaders`, and the fence's rules
  ([chrome.md](chrome.md)). A new fenced starter of this kind must also be named in the Linux layer's short list of programs that may ask for a large fence
  ([`kernel/addons/linux/ux_fence.c`](../kernel/addons/linux/ux_fence.c)).
- **A single file with a fixed hash:** like Discord's installer or Windscribe's package: version, size and SHA-256 in the code
  ([`user/discord/discord.h`](../user/discord/discord.h)).

Never put the maker's files in the repository, and never run a package's install scripts.
