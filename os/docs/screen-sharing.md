# Screen sharing in Discord

Discord can show one of your screens in a call or a Go Live, after you pick it in a window of DeviOS's own. This document says what you see, and for
developers how it works without PipeWire, a desktop portal or a system D-Bus, which DeviOS does not have. Discord itself: [discord.md](discord.md).

## What you see

- Discord's **Share your screen** opens DeviOS's own window, **Share your screen**: one button for each screen, and Cancel. The buttons wake after 0.7 s,
  so a click meant for Discord's window cannot land on one. Esc, closing the window, or two minutes without an answer: Discord hears no.
- While a screen is shown, a window **Screen sharing** says so and has **Stop sharing**. Closing that window stops too. Discord hears that the share ended
  and closes its stream.
- The picture is the whole screen as it is drawn: at most 30 frames a second (20 above 1920x1080), and one a second when nothing changes.
- **Never the lock screen:** while the screen is locked, nothing is granted.
- **Not there:** one window alone (only whole screens), the sound of other programs, and Discord's "remember this choice" (every share asks).

## How it works

```
Discord (behind the fence)               dv-discord's waiting process (behind the fence)        dv-compositor
 voice module: ashpd on zbus  --D-Bus-->  dc_bus.c: a session bus, ~/.cache/discord/bus
                                          dc_portal.c: org.freedesktop.portal.ScreenCast  --dv_cast_v1.ask-->  the picker window
                              <-Response- node, size                                         <--granted----
 OpenPipeWireRemote           <--an fd--  a new socket to dv-compositor, opened by the starter
 libpipewire-0.3.so.0 (DeviOS's own) on that fd  ---------- dv_cast_v1.open(node) ------------------>  a pool of 3 pictures (memfd)
                              <-------------------------- buffers, frame(i) / release(i) -----------
```

### The compositor: `dv_cast_v1`

[`user/comp/wl_cast.h`](../user/comp/wl_cast.h) (included by [`wl_server.c`](../user/comp/wl_server.c)) adds a Wayland global for fenced clients only.

| Request or event | Meaning |
|---|---|
| `ask` (request) | shows the picker. Only a package's own starter may ask ([`fence_known`](../user/comp/wl_fence.h)); today that is `dv-discord` |
| `granted`, `refused`, `ended` (events of the grant) | the screen picked and a random number (PipeWire's node id on Discord's side); or no; or Stop sharing / the screen is gone |
| `open(node)` (request) | a stream of pictures of a granted screen, for any client of the same fence |
| `buffers`, `frame(i)`, `ended` (events of the stream) | the pool (a memfd of 3 pictures, XRGB8888, which is PipeWire's BGRx); picture `i` is the client's until it sends `release(i)` |

A grant's number works only in the fence that asked for it. The compositor copies the screen into a free picture after a frame that changed something.
That costs about 8 MB a copy at 1920x1080. At most 4 shares and 4 streams exist at a time, for all programs together. The copies are read from the
compositor's canvas in ordinary memory, never from the screen's own picture: an NVIDIA head's picture is the card's memory, mapped write-combined, and
reading it back took 100-180 ms a copy (the desktop fell to 2-8 frames a second during a share); from the canvas a copy takes about 0.3 ms.

A fenced program cannot click the picker (no program makes input for another) or cover it: DeviOS's windows come to the front, the program's open behind.

### The bus: [`user/discord/dc_bus.c`](../user/discord/dc_bus.c)

The starter's process that waits behind the fence already is the sound server for Discord's calls ([`dc_pulse.c`](../user/discord/dc_pulse.c)). It is also a
tiny D-Bus, for Discord alone: `DBUS_SESSION_BUS_ADDRESS=unix:path=/home/user/.cache/discord/bus`.

- It has the driver `org.freedesktop.DBus` and the portal as `:1.0`, and passes nothing from one client to another (a call to any other name gets
  `ServiceUnknown`).
- Only Discord's own processes get in: the Linux layer keeps everybody outside off a large fenced program's sockets, and the bus checks `SO_PEERCRED`
  once more. It lets in itself, or a process whose `/proc/PID/status` it can open: inside the fence `/proc` shows only the processes of the same
  fence. (Asking the fence directly does not work there: the fence's own call is refused inside it.)
- Nonsense closes that connection; a client that does not read is closed past 1 MB. The waiting process must never fall, because its end would end Discord.

### The portal: [`user/discord/dc_portal.c`](../user/discord/dc_portal.c)

`org.freedesktop.portal.ScreenCast` version 4, monitors only. `CreateSession`, `SelectSources` and `Start` answer with the request's path and then its
`Response` signal; `Start` asks the compositor. `OpenPipeWireRemote` hands Discord a socket to the compositor, which counts it as Discord's.
`Session.Close`, or Discord leaving the bus, destroys the grant and the share ends. Other portals (FileChooser, Settings) answer with errors, so Chromium
finds none and behaves as before.

### libpipewire: [`user/discord/pw/`](../user/discord/pw/)

DeviOS's own `libpipewire-0.3.so.0`, installed in `/usr/lib/discord/lib` and found through `LD_LIBRARY_PATH`. It has the 67 functions Discord's voice
module looks up with `dlopen`, built over `dv_cast_v1` instead of PipeWire's protocol:

- a registry with the granted screen as one `Video/Source` node, its format (BGRx at the screen's size), and a stream whose buffers are MemFd (the pool's
  pictures, read-only);
- no C library and no relocations: one flat file laid out by [`pw.ld`](../user/discord/pw/pw.ld) and `pw_elf.asm`;
- `pw_context_connect` without an fd says no: only the portal's fd leads anywhere.

When `~/.cache/discord/pwcast.log` exists, the library writes there what it does and which formats Discord offers.

## Log lines

| Who | Lines |
|---|---|
| dv-compositor | `cast: ...` (asked, granted, refused, ended) |
| dv-discord, in the log as `app dv-discord: ...` | `discord portal: a screen is shared (WxH)`, `discord portal: the share ended`, `discord portal: dv-compositor: ...`, `discord bus: a connection from outside Discord's fence, closed`, `discord: no bus for screen sharing: ...` (Discord then runs without it) |
| Discord itself | `~/.config/discord/logs/discord-webrtc_0`: the `capture_linux::picker` lines (`Portal not available: ...` when the bus said no) |

## Limits and known problems

- **A real call with a shared screen has not been tried yet.** The parts were tested on their own: the library against a stand-in compositor, the bus
  and portal against GLib's GDBus and against broken input. What to look at in a real call: that Discord's voice module takes MemFd buffers on its
  processor path, the colours and size of the picture, the frame rate, and that Stop sharing ends it on Discord's side.
- Whole screens only, no single windows, no sound of other programs.
- Only Discord uses it so far.
