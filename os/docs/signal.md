# Signal Desktop

Signal's own desktop app runs on DeviOS through the [Linux layer](linux-programs.md). This document is for people who install it and for developers who
want to know how the package fetches, checks and fences it.

The package `app-signal` holds **nothing of Signal's**. Its starter, `dv-signal`, fetches Signal Desktop from Signal's own signed apt repository on the
computer that uses it, checks Signal's signature, keeps it up to date, and starts it behind the [fence](fence.md). It works the same way as
[Google Chrome](chrome.md).

## Using it

`app-signal` is in the section **On request**: Software lists it only on computers whose `/etc/devios/offers` has a line `app-signal`. The command works on
any computer:

```
pkg install app-signal
echo app-signal >> /etc/devios/offers        # optional: Software lists it from now on
```

It also brings `lib-debian` (Debian's glibc, libraries, fonts and keyboard data).

Then Start menu > **Signal for DeviOS**. The first start shows "Fetching Signal from signal.org (about 125 MB)." and takes a few minutes; Signal's window
opens by itself. **Linking Signal to your phone** (the QR code in Signal's window) is your own step.

| Command | What it does |
|---|---|
| `dv-signal [sgnl://... \| signalcaptcha://...]` | starts Signal; the first time, it is fetched first |
| `dv-signal --update` | asks Signal's repository now |
| `dv-signal --installer FILE` | installs a Signal `.deb` you already have; it must be the exact file Signal's signed list names |

Look for `signal: ... installed from Signal, signature and hashes right` and `signal: started behind the fence` in the log. If a start says "the fence that
keeps it in its place is not in this DeviOS", the Linux layer (`linux.ko`) is older than the package.

## Where things are

| What | Where |
|---|---|
| the starter `/usr/bin/dv-signal` | its source is not in this repository yet |
| Signal Desktop itself | `/usr/lib/signal-desktop/VERSION/`: the package's `opt/Signal`, unchanged. Only the starter writes there |
| state | `/var/lib/devios/signal/`: `version`, `checked` (time, and the Release's date), `signal.png` (Signal's own 256x256 icon from the package), `busy` while a fetch runs |
| inside the fence | `/usr/lib/dv-signal/xdg-open` (the starter again: a web link asks the desktop) and `alsa.conf` |
| Debian's loader | [`/etc/devios/loaders`](../data/etc/devios/loaders) has the line `/usr/lib/signal-desktop/ /usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2` |
| Start menu | `signal.desktop`: "Signal for DeviOS", `X-DeviOS-Fence=1`, the `sgnl` and `signalcaptcha` links. The file must be named `signal.desktop`: the compositor knows a fenced app by its starter `/usr/bin/dv-ID` and the entry `ID.desktop` (`fence_known` in [`user/comp/wl_fence.h`](../user/comp/wl_fence.h)) |

## Signal's key

| | |
|---|---|
| user ID | Open Whisper Systems |
| key | RSA 4096, made 2017-04-05, no expiry |
| fingerprint | `DBA3 6B51 81D0 C816 F630 E889 D980 A174 57F6 FB06` |
| file | `https://updates.signal.org/desktop/apt/keys.asc`, the one Signal's own instructions on `https://signal.org/download/linux/` fetch |

The key's one subkey (`1676 2A26 03D5 B6EE A51B 0CB3 78BA ECFF 0E46 390F`) may only encrypt and is left out.

**How the fingerprint was checked.** Signal's pages state no fingerprint for the apt key (`signal.org/download/linux` shows one only for the AppImage, which
is another key). So three things were checked: the key came over HTTPS from Signal's server at the address Signal's page names; its fingerprint is the one
third parties list for Signal's apt key (for example Kicksecure's Signal page, and apt's `NO_PUBKEY D980A17457F6FB06` in users' reports); and the Release
that Signal serves is signed by it. Should Signal ever publish the fingerprint, compare it.

[`tools/chrome/mkkeys.py`](../tools/chrome/mkkeys.py) writes the C table: `mkkeys.py KEY user/signal/sg_keys.h signal`. It leaves out keys whose flags say
they may not sign. Signal's `Release.gpg` is a version 4 signature, RSA, SHA-256, made by the primary key.

## How Signal is fetched and kept new

The repository is the one Signal's `signal-desktop.sources` sets up: `https://updates.signal.org/desktop/apt`, suite `xenial`, component `main`, `amd64`.

1. `dists/xenial/Release` and `Release.gpg`: Signal's signature must fit and the Release must say `Suite: xenial`. (Signal's Release has no `Valid-Until`.)
2. `main/binary-amd64/Packages`: its size and SHA-256 as the signed Release names them.
3. The **newest** `signal-desktop` entry (`signal-desktop-beta` in the same list is never taken): `Filename`, `Size`, `SHA256`. The fetched `.deb` must
   match both.
4. Its `data.tar.xz`, taken out of the `.deb` and unpacked by DeviOS's `dvtar`. One rename makes `opt/Signal` the folder `/usr/lib/signal-desktop/VERSION`.
   The icon `usr/share/icons/hicolor/256x256/apps/signal-desktop.png` becomes `/var/lib/devios/signal/signal.png`. The package's install scripts (the
   `/usr/bin/signal-desktop` link, a setuid `chrome-sandbox`, AppArmor, polkit) never run: none of it is wanted behind the fence.

- **Never older.** **Once a day** at a start, in a separate process; the Signal that starts is the one already there. Versions nothing runs any more are
  deleted.
- Signal's own updater cannot write to `/usr/lib/signal-desktop` from behind the fence. Updates come through `dv-signal`, as apt would bring them.
- An example: Signal 8.39.3, the `.deb` 122,991,208 bytes, unpacked 354 MB. A fetch needs about 600 MB free while it runs.

**What Signal needs.** `signal-desktop` and `chrome_crashpad_handler` name glibc's loader `/lib64/ld-linux-x86-64.so.2` (hence the loaders line). Every
library they and the native modules name (`@signalapp/libsignal-client`, `ringrtc`, `@signalapp/sqlcipher`, `fs-xattr`) is in `lib-debian`, except
`libffmpeg.so`, which lies beside Signal (RPATH `$ORIGIN`). ringrtc (calls) opens `libpulse.so.0` and talks to the starter's PulseAudio server.

## Behind the fence

The fence flags are `DVFP_BIG | DVFP_NET | DVFP_WAYLAND | DVFP_SOUND`. The Linux layer lets `/usr/bin/dv-signal` ask for `DVFP_BIG`
([`kernel/addons/linux/ux_fence.c`](../kernel/addons/linux/ux_fence.c)).

| | |
|---|---|
| read and write | the profile `HOME/.config/Signal` (messages, attachments, the database: the same folder as on any Linux), `HOME/Downloads`, `HOME/.cache/signal-desktop` (its `/tmp`) |
| start | Signal's own `signal-desktop` and `chrome_crashpad_handler` of the current version, and the starter's `xdg-open` |
| not open | the rest of your home, the system, other programs |

What the fence refused is written to `HOME/.cache/signal-desktop/fence-report.txt`.

Options: `--no-sandbox --ozone-platform=wayland --disable-gpu --disable-http-cache --password-store=basic --disable-features=MediaRouter`, the display scale
as for Chrome, and a `sgnl://` or `signalcaptcha://` link after `--`. The environment is like Chrome's, with `/usr/lib/dv-signal` first in `PATH`, no
`LD_LIBRARY_PATH` and no D-Bus. What Signal prints is thrown away.

**Its database key, plainly.** Signal encrypts its database with a key that it protects through Electron's safeStorage. On Linux that needs a keyring on a
D-Bus session bus, and DeviOS has none, so the starter passes `--password-store=basic`: the key is in `HOME/.config/Signal/config.json` as good as plain
text, as on any Linux without a keyring. Behind the fence no other fenced app can read it; any program outside the fence that can read your home can.

## Limits and known problems

- **No desktop notifications** for new messages: Electron shows them through libnotify and a D-Bus notification service, which DeviOS does not have.
  Signal's window and its taskbar entry work; the tray icon does not.
- **Links back into Signal** (`sgnl://`, `signalcaptcha://` from the browser) are not routed: `xdg-open` with them goes to DeviOS's session, which opens web
  pages only. Signal asks for a captcha rarely; if it does, hand the link over by hand with `dv-signal 'signalcaptcha://...'` in a Terminal (not tried).
- No GPU and no HTTP cache, as for Chrome.
- **Tested so far:** the signature check and the fetch, against Signal's real repository (a changed file, a changed or cut signature, and another maker's
  Release are refused). **Not tried yet:** Signal's window behind the fence on a real machine, linking to a phone, calls and the camera.
