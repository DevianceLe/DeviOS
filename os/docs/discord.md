# Discord

Discord's own Linux app runs on DeviOS through the [Linux layer](linux-programs.md), with voice calls, the camera and screen sharing. This document is for
people who install it and for developers who want to know how the package fetches and fences it.

Discord for Linux is an Electron program (Chromium inside) built for glibc. The package `app-discord` holds **nothing of Discord's**: only a starter,
`dv-discord`, a small PipeWire library of DeviOS's own, and a Start menu entry. Discord itself comes from Discord, on your computer, at the first start. The
outside files and their hashes: [discord-files.md](discord-files.md). Screen sharing: [screen-sharing.md](screen-sharing.md).

## Using it

1. Install it: Software > Programs > **Discord**, or in a Terminal:

   ```
   pkg install app-discord
   ```

   This also brings `lib-debian`: Debian's glibc, the libraries Discord needs, fonts, GTK's settings and the keyboard data.
2. Start it: Start menu > **Discord**.
3. The first start fetches Discord's installer, which shows its own window ("Discord Setup") with a progress bar while it downloads the app, about 150 MB.
   Then Discord opens its login page. Signing in is your step.

If Discord cannot start, `dv-discord` says why in a notice and on its standard error, and ends with a non-zero status. It never starts Discord without the
fence.

What Discord keeps:

| Where | What |
|---|---|
| `/home/user/.config/discord` | the app, its updates and its settings (about 500 MB) |
| `/home/user/.cache/discord` | temporary files, the sound socket, the D-Bus socket for screen sharing |
| `/home/user/Downloads` | the only other folder it can see |
| `/var/lib/devios/discord` | its picture for the taskbar, where Discord itself cannot write |

Removing the package leaves these folders.

## What is fetched, from where

1. `dv-discord` fetches Discord's installer, its Debian package `https://stable.dl2.discordapp.net/apps/linux/VERSION/discord-VERSION.deb`. The version,
   size and SHA-256 are fixed in [`user/discord/discord.h`](../user/discord/discord.h); any other file is refused. Four files are taken out of it; its
   install script never runs.
2. Discord's installer asks `updates.discord.com` for the newest version and fetches the app and five modules from `stable.dl2.discordapp.net`, together
   about 148 MB. It checks them against Discord's own list. **This is whatever is newest that day**: DeviOS does not hold Discord's updates back.
3. Discord then loads its web page from `discord.com` at every start.
4. **Discord asks Cisco for OpenH264** (`ciscobinary.openh264.org`) as soon as its page loads, before anybody signs in. The package cannot stop that without
   changing Discord: Discord turns its own `openH264Enabled` setting back on. Without the file nothing breaks; Discord only loses sending H.264 video.

## Where things are

| What | Where |
|---|---|
| the starter `/usr/bin/dv-discord` | [`user/discord/`](../user/discord/): [`dc_main.c`](../user/discord/dc_main.c) the start behind the fence (and one Discord at a time, and the end of what it leaves behind), [`dc_get.c`](../user/discord/dc_get.c) the installer, [`dc_link.c`](../user/discord/dc_link.c) web links, [`dc_wl.c`](../user/discord/dc_wl.c) notices on the desktop, [`dc_pulse.c`](../user/discord/dc_pulse.c) the sound server for calls, [`dc_bus.c`](../user/discord/dc_bus.c) and [`dc_portal.c`](../user/discord/dc_portal.c) the D-Bus and screen-cast portal, [`dc_tray.c`](../user/discord/dc_tray.c) its tray icon; build rules [`mk/discord.mk`](../mk/discord.mk) |
| `/usr/lib/discord/xdg-open` | the same program again: what Discord calls for a link in a message |
| `/usr/lib/discord/lib/libpipewire-0.3.so.0` | DeviOS's own PipeWire stand-in for screen sharing ([`user/discord/pw/`](../user/discord/pw/)) |
| Debian's glibc and 113 libraries | `/usr/lib/x86_64-linux-gnu`, package `lib-debian` (shared with Chrome and Signal) |
| which loader Discord gets | [`/etc/devios/loaders`](../data/etc/devios/loaders), a line `FOLDER/ LOADER` ([`kernel/addons/linux/elf.c`](../kernel/addons/linux/elf.c)) |
| fonts, GTK's schemas, keyboard data | `/usr/lib/dv-debian/` (package `lib-debian`), through [`user/include/debdata.h`](../user/include/debdata.h). Without them GTK ends Discord within two seconds (no keymap), Discord draws no text, and GTK's dialogs crash |
| the sound card for ALSA | `/usr/lib/discord/alsa.conf` |
| name and picture in the taskbar | from the entry `discord.desktop` (`X-DeviOS-Fence=1`), never from what Discord says about itself: the compositor finds the entry by the program that started it |

## How Discord is started

Discord runs behind the [fence](fence.md) with `DVFP_BIG | DVFP_NET | DVFP_WAYLAND | DVFP_SOUND`: 64 GB of mapped memory, 600 processes and threads, 4 GB of
new disk data. It may start only its own programs and the starter's `xdg-open`.

| Option | Why |
|---|---|
| `--no-sandbox` | Chromium's own sandbox needs namespaces and seccomp, which the Linux layer does not have; the fence stands around all of Discord instead. It does not separate Discord's processes from each other |
| `--ozone-platform=wayland` | DeviOS's compositor |
| `--disable-gpu` | left out when a card offers its render node and Debian's Mesa is installed (package lib-debian-gpu): then dv-discord walks in with `DVFP_GPU` and Discord draws with the card ([gpu-unified.md](gpu-unified.md)). Without them Discord draws with the processor, and the log says why |
| `--disable-features=HardwareMediaKeyHandling,MediaSessionService,SpareRendererForSitePerProcess` | media keys and the media session ask D-Bus, which the fence refuses every time; the spare renderer is a process of 100 to 200 MB kept ready for a site Discord never opens |
| `--disable-http-cache`, only while the open-file limit is under 4096 | Chromium's network process keeps one file open for each cache entry. With the current limit of 8192 a program, Discord keeps its cache |

The environment sets `PULSE_SERVER` (the starter's sound server), `DBUS_SESSION_BUS_ADDRESS` (the starter's bus, for screen sharing only),
`LD_LIBRARY_PATH=/usr/lib/discord/lib`, the `lib-debian` font, schema and keyboard paths, `TZ`, and dark mode when the desktop is dark (Discord's "Sync
with computer"). What Discord prints is thrown away: there could be names and messages in it.

Two details the starter handles:

- **Discord restarts itself** after installing and after updates. The process that entered the fence must outlive that, so it is the starter's own.
- **Links that start with `..`**: Discord's installer makes one for its voice module. The fence's rules for links are in [fence.md](fence.md).

## One Discord at a time

Discord's own lock (Chromium's ProcessSingleton, which hands a second start to the first) does not see across fences: in a new fence the first
one's process is not there, so its lock counts as stale, and two Discords ran at once (the second one's sound server took the first one's socket,
and the call's sound broke). So:

- The dv-discord that runs (the one outside the fence) has a door, `/run/dv-discord.sock` (its pid in `/run/dv-discord.pid`). A second `dv-discord`
  (Start menu, a `discord://` link) knocks, says `show` or `show LINK`, gets `1` and ends with status 0; no second fence. The one that runs then:
  1. asks dv-compositor through `dv_session_v1.show_fence` (request 7, version 3; [wayland.md](wayland.md)) to bring its fence's window to the
     front, a minimised one too, and to let a window that Discord shows within 10 s come to the front once. Only a package's starter may ask, only
     for its own fence; it counts as no click (no web link, no paste). With an older dv-compositor a notice says "Discord is open already: its icon
     is beside the clock."
  2. tells the process behind the fence through a pipe: for `show`, Discord's tray icon gets Activate (as a left click); for a link, and for `show`
     when no Discord runs in the fence any more, Discord's own program starts once more in the same fence with `--url -- LINK`, the way a Linux
     desktop starts it, and Chromium's lock hands it to the Discord that runs.
- Only a dv-discord may knock (SO_PEERCRED: `/proc/PID/exe` is `/usr/bin/dv-discord` or the same file as the one that runs); nothing behind any
  fence can reach the door. A door whose dv-discord has gone is cleared away by the next start; one whose dv-discord lives but does not answer
  within 4 s (it is still fetching Discord) gives "Discord is starting already".

## What Discord leaves behind

Discord restarts itself when its voice engine stops answering, and after its updates, through Electron's relauncher: `Discord --type=relauncher`
asks for SIGUSR2 at its parent's end (`prctl(PR_SET_PDEATHSIG)`), tells the old Discord it may go, waits for the signal, and then starts Discord anew.
linux.ko now keeps and sends that signal (`pdeath_set`, `pdeath_send` in `kernel/addons/linux/linux.c`); before, Discord vanished at such a restart
and the relauncher waited for good, holding the fence.

Also: once the starter's own child (Discord's installer program, which starts the app and goes) has ended, the process behind the fence looks every
2 s at the other processes of its fence. A Discord that runs has a browser process with dozens of threads: while any process has more than one thread
nothing happens. When only single-threaded ones are left for 15 s, each gets SIGUSR2 first (a relauncher that still waits then starts Discord: the
log says `discord: Discord started again: its restart had waited for the end of the one before`), 3 s later SIGTERM if it is still there, 3 s after
that SIGKILL; then the fence and the dv-discord outside end. Each is signalled by its pid, never -1. The log gets one line, with no names.

## The tray icon

- **Discord's icon is in the taskbar's tray**, left of the system's icons: Discord's own picture (its unread badge with it), its tooltip; a click shows
  its window (also after "minimize to tray"), a right click its menu (Open Discord, Mute, Deafen, Quit Discord ...) as DeviOS's own, and a choice does
  it there. It goes when Discord ends.
- **How:** Electron on Wayland knows one tray, KDE's StatusNotifierItem on the session bus. The process behind the fence is its watcher and host
  ([`dc_tray.c`](../user/discord/dc_tray.c), on `dc_bus.c`): it asks the item for its picture (IconPixmap, made 32x32), tooltip and menu
  (com.canonical.dbusmenu's GetLayout, flat) and again after each of its signals, and hands them to dv-compositor through `dv_tray_v1`
  (`user/include/dvtray.h`, `user/comp/wl_tray.h`; the fence lets a package's own program have it, DeviBuilder's apps not), which gives them to
  dv-shell (`user/shell/sh_taskbar.c`). The clicks go back the same way and become Activate, AboutToShow and Event. A left click also brings
  Discord's window to the front (a program on Wayland cannot raise its own).
- **Only with a tray:** while dv-compositor has no `dv_tray_v1` nobody owns `org.kde.StatusNotifierWatcher`, and Discord keeps its window when it is
  closed, as before.
- Nothing of Discord's is logged: no tooltip, no menu label.

## Sound, microphone, camera

- **Calls go through Discord's own voice library** (`discord_voice`), not Chromium's. It knows only PulseAudio; without a server its calls are silent both
  ways. So the starter's process that waits behind the fence is a small PulseAudio server ([`dc_pulse.c`](../user/discord/dc_pulse.c)): protocol version
  13, playback, recording, device lists and latency, on the socket `/home/user/.cache/discord/sound`. Each stream goes to DeviOS's sound server as an ALSA
  stream. There is one output and one input. Changing the system volume, the microphone level or the input is refused ("access denied"); other programs'
  sound cannot be recorded. Chromium's part of Discord (notification sounds) uses the same server.
- **Buffering:** a call's stream starts with 60 ms queued at the card and adds 20 ms each time it runs dry, up to 160 ms, the way PulseAudio raises its
  watermark. Discord is asked for that plus 40 ms. Without this, a stream ran dry several times a second, because `poll()` on DeviOS can return 30 to 80 ms
  late.
- **The microphone shows in the tray** ("Microphone in use by Discord") while Discord records. When Discord mutes by stopping its stream, the sign goes.
- **The camera** is `/dev/video0` to `/dev/video3` ([fence.md](fence.md)).
- **Video formats:** Discord's library decodes AV1, H.264, H.265 and VP8 and encodes VP8 (and H.264 once it has OpenH264).
- **Screen sharing:** a whole screen, picked in DeviOS's own window ([screen-sharing.md](screen-sharing.md)).

## Limits and known problems

- **Not tried yet:** a full call with another person. A call of the voice library to itself works: the two ends find each other over UDP and exchange
  sound packets without loss, and the camera's preview runs at 30 frames a second. What goes out in that test is silence, apparently waiting for the
  end-to-end encryption that Discord's server sets up.
- No sound of other programs in a shared screen; no second output or input to choose.
- DeviOS's `curl` does not read `/etc/hosts`, so an entry there does not keep Discord's installer from being fetched.
- Discord's terms do not allow third-party clients, so DeviOS runs Discord's own app rather than a client from Alpine.
