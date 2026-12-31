# Google Chrome

Google Chrome for Linux runs on DeviOS through the [Linux layer](linux-programs.md). This document is for people who install it and for developers who
want to know how the package fetches, checks and fences it.

The package `app-chrome` holds **nothing of Google's**. It holds a small starter, `dv-chrome`, and a Start menu entry. On the computer that uses it, the
starter fetches Chrome from Google's own Debian repository the first time it runs, checks Google's signature, and keeps Chrome up to date. Where every
file comes from, with versions and hashes: [chrome-files.md](chrome-files.md).

## Using it

1. Install it: Software > Programs > **Google Chrome**, or in a Terminal:

   ```
   pkg install app-chrome
   ```

   This also brings `lib-debian`: Debian's C library (glibc), the libraries Chrome needs, fonts, GTK's settings and the keyboard data.
2. Start it: Start menu > **Google Chrome**, or `dv-chrome https://example.com` in a Terminal.
3. The first start shows a notice, "Fetching Google Chrome from Google (about 150 MB)...", then "Google Chrome is here and checked. Setting it up...". Chrome
   opens by itself. On a fast line that takes about a minute; the fetch needs about 620 MB of free space while it runs.
4. Chrome shows Google's own first pages, including Google's additional terms of service (Cancel or Accept). Accepting them, and signing in to a Google
   account, are your own steps.

If something goes wrong (no internet, a check that fails), a notice says why and the next start tries again. Chrome never starts unchecked.

| Command | What it does |
|---|---|
| `dv-chrome [ADDRESS ...]` | starts Chrome, or hands the addresses to the Chrome that already runs; the first time, Chrome is fetched first |
| `dv-chrome --update` | asks Google's repository now and installs a newer Chrome |
| `dv-chrome --installer FILE` | installs Google's `.deb` that you already have; it must be the exact file Google's signed list names |

Chrome can be your default browser: Settings > Programs > **Default browser** ([settings-list.md](settings-list.md)). With no choice made, web links go
to Chrome, then Firefox. With neither installed, DeviOS says so and asks you to install one in Software.

## Where things are

| What | Where |
|---|---|
| the starter `/usr/bin/dv-chrome` | [`user/chrome/`](../user/chrome/): [`cr_main.c`](../user/chrome/cr_main.c) the start behind the fence, [`cr_repo.c`](../user/chrome/cr_repo.c) Google's repository, [`cr_pgp.c`](../user/chrome/cr_pgp.c) the OpenPGP check, [`cr_keys.h`](../user/chrome/cr_keys.h) Google's keys (written by [`tools/chrome/mkkeys.py`](../tools/chrome/mkkeys.py)); the notices and the PulseAudio server come from Discord's starter ([`user/discord/dc_wl.c`](../user/discord/dc_wl.c), [`dc_pulse.c`](../user/discord/dc_pulse.c)) and are compiled in; build rules in [`mk/chrome.mk`](../mk/chrome.mk) |
| Chrome itself | `/usr/lib/google-chrome/VERSION/`: Google's `opt/google/chrome`, unchanged. Only `dv-chrome` writes there |
| state | `/var/lib/devios/chrome/`: `version`, `checked` (when Google was last asked, and the date of the Release taken), `chrome.png` (Google's own 256x256 logo from the package), `busy` while a fetch runs |
| Debian's glibc and libraries | package `lib-debian`, in `/usr/lib/x86_64-linux-gnu/` |
| which loader Chrome gets | [`/etc/devios/loaders`](../data/etc/devios/loaders): programs below `/usr/lib/google-chrome/` get Debian's `ld-linux-x86-64.so.2` ([`kernel/addons/linux/elf.c`](../kernel/addons/linux/elf.c)) |
| fonts, GTK's schemas, keyboard data | `/usr/lib/dv-debian/` (package `lib-debian`, shared with Discord and Signal; [`user/include/debdata.h`](../user/include/debdata.h)): `fonts.conf`, `fonts/` (Liberation, DejaVu, Noto Color Emoji), `schemas/gschemas.compiled`, `xkb/` |
| the sound card for ALSA | `/usr/lib/dv-chrome/alsa.conf` (only used when there is no PulseAudio server) |
| Start menu entry | [`chrome.desktop`](../data/usr/share/applications/chrome.desktop) with `X-DeviOS-Fence=1`; the compositor finds the entry by the program that started Chrome, never by what Chrome says about itself |

## How Chrome is fetched and kept new

The starter does what apt does with Google's repository `https://dl.google.com/linux/chrome/deb/`:

1. It fetches `dists/stable/Release` and `Release.gpg`. The signature (OpenPGP version 4, RSA, SHA-256, armoured or binary) must be made by
   **Google's Linux package signing key** in `cr_keys.h`: the primary key or one of its signing subkeys that has not expired. A key that has expired
   (when the clock can be trusted), another kind of signature, or a critical part the checker does not know: refused.
2. It fetches `main/binary-amd64/Packages` and checks its size and SHA-256 against the signed Release.
3. It takes the `google-chrome-stable` entry: Version, Filename (must lie in `pool/main/g/google-chrome-stable/` and end in `_amd64.deb`), Size and
   SHA-256. The fetched package must match both.
4. It takes `data.tar.xz` out of the `.deb` (an `ar` archive) and unpacks it with DeviOS's own `dvtar` into `/usr/lib/google-chrome/.new`. One rename
   makes `opt/google/chrome` the folder `/usr/lib/google-chrome/VERSION`. The package's install scripts (apt sources, cron job, the sandbox's setuid
   helper) never run.

Rules around it:

- **Never older.** A Release older than the last one taken, or a version that is not newer than the installed one, is not taken. (Google's Release has no
  `Valid-Until`, so this is the only guard against an old copy being replayed.)
- **Once a day.** When the last look is a day old, a start asks Google again in a separate process. Chrome starts at once with the version it has; a new
  version is used from the next start.
- **Old versions go.** Versions that are not current and that no process uses are deleted. A running Chrome keeps its folder.
- **One fetch at a time** for all accounts (`busy` holds the pid). A second account's first start waits for it.
- The log names the version and the size only, never an address, a name or an account.

## How Chrome is started

Chrome runs **behind the fence or not at all** ([fence.md](fence.md)). Everything in DeviOS runs as root, and Chrome's own sandbox needs user and PID
namespaces, seccomp-BPF and per-process rights, none of which the Linux layer has. So the fence stands around all of Chrome instead.

The options and why:

| Option | Why |
|---|---|
| `--no-sandbox` | Chrome's sandbox cannot run (above); the fence takes its place |
| `--ozone-platform=wayland` | DeviOS's compositor speaks Wayland |
| `--disable-gpu` | left out when a card offers its render node and Debian's Mesa is installed (package lib-debian-gpu): then dv-chrome walks in with `DVFP_GPU` ([gpu-unified.md](gpu-unified.md)). Without them Chrome draws and decodes video with the processor |
| `--disable-http-cache` | Chromium's network process keeps one file open for each cache entry; this was needed when a program could have only 256 open files |
| `--password-store=basic` | DeviOS has no keyring service (see Limits) |
| `--no-default-browser-check` | DeviOS has its own default browser setting |
| `--disable-features=MediaRouter` | casting looks for devices on the home network, which the fence refuses |
| `--user-data-dir=HOME/.config/google-chrome` | the profile, as on any Linux |
| scale | above 100 %, `--enable-features=WaylandFractionalScaleV1` when the desktop offers `wp_fractional_scale_manager_v1`, else `--force-device-scale-factor` with the account's scale |
| dark mode | when the desktop is dark, Chrome's "Device" mode follows it ([`user/include/lxlook.h`](../user/include/lxlook.h)) |

Addresses are only taken as `http://` or `https://`, after `--`.

The environment: the account's `HOME` and `USER`, `LANG=C.UTF-8` (Chrome's menus are in English), `TZ` (the caller's, else the zone of DeviOS's clock from
`/etc/devios/clock.conf`), `PULSE_SERVER`, `FONTCONFIG_FILE`, `GSETTINGS_SCHEMA_DIR` with `GSETTINGS_BACKEND=memory`, `XKB_CONFIG_ROOT`, `NO_AT_BRIDGE=1`,
and no D-Bus. What Chrome prints is thrown away, because addresses and names could be in it.

The keyboard data matters: GTK compiles a keymap by name when Chrome opens its second Wayland connection, before the desktop's keymap arrives. Without any
xkb data, libxkbcommon has no context and Chrome crashes within two seconds. That is why `lib-debian` carries the data, so Chrome needs nothing from
`alpine-base` to start.

### What the fence allows Chrome

The fence flags are `DVFP_BIG | DVFP_NET | DVFP_WAYLAND | DVFP_SOUND`. Only a few starters may ask for `DVFP_BIG`; the list is in
[`kernel/addons/linux/ux_fence.c`](../kernel/addons/linux/ux_fence.c).

| | |
|---|---|
| read and write | the Chrome profile `HOME/.config/google-chrome`, your `HOME/Downloads`, Chrome's cache `HOME/.cache/google-chrome` (also its `/tmp`) |
| read only | `/usr`, `/lib` (the system's programs and libraries, Chrome itself) and a short list of `/etc` files (fonts, time zone, certificates, hosts) |
| start | Chrome's own `chrome` and `chrome_crashpad_handler` of the current version, nothing else |
| network | public addresses and the name servers; never this computer, the home network, or a port of its own |
| desktop | its own windows; the whole screen only after your click; no picture of other windows; no other program's clipboard unless you paste |
| sound, microphone, camera | playing and recording through DeviOS's sound server (the tray shows "Microphone in use by Google Chrome"); no volume or input changes; `/dev/video0` to `/dev/video3` |
| size | 64 GB of mapped memory, 1500 processes and threads, 8 GB of new disk data per run |

Not open to Chrome: the rest of your home (Documents, Pictures, other programs' settings), other accounts' homes, system files, the system's commands,
other programs' processes. What the fence refused, by name, is written to `HOME/.cache/google-chrome/fence-report.txt` at each start (40 lines at most). The
system log has only the kind of each refusal.

The fence does not separate Chrome's own processes from each other. A page that broke into Chrome's renderer has what Chrome has: your sign-ins, your
profile and your Downloads.

## Limits and known problems

- **Uploads come from Downloads only.** The file chooser shows only Downloads; to upload a photo, put it there first.
- **Saved passwords** are kept in the profile, obscured but not encrypted with a secret, as Chrome on Linux does without a keyring. With Google sync they
  come back from the Google account anyway.
- **Video calls (WebRTC)** are unreliable. The Linux layer gives a fenced program no netlink, so glibc's `getifaddrs` and Chrome's address tracker find
  nothing; WebRTC finds the computer's address only through its fallback.
- **No HTTP cache.** Pages load again from the network.
- **No GPU.** Everything is drawn by the processor.
- **Updates:** Chrome's own updater does not run on Linux; `dv-chrome` does the job. A new Chrome that needs a library `lib-debian` lacks stops at once, and
  `dv-chrome` says so in a notice. The previous version is gone by then.
- `xdg-open` inside Chrome (show a download in its folder, `mailto:` links) does nothing.
- **Printing:** only "Save as PDF" (into Downloads): Chrome's own print dialog was not tried with DeviOS's print service. The saved PDF prints with
  `dv-print FILE.pdf` or the PDF viewer's Print ([printing.md](printing.md)).
- **Processor:** Google asks for a 64-bit processor with SSE3. Chrome uses AVX and AVX2 only behind run-time checks, so it runs on processors without AVX.
