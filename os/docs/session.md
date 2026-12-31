# The session manager

The session manager, `dv-session`, starts programs, keeps track of their windows, and brings a program back in the same
windows after an update or a crash. It also runs the boot jobs and holds the desktop back until the start has settled. This
document says what you see, which commands talk to it, what a program's `.desktop` file can ask for, and how the restart in
place works, for anyone who writes a program for DeviOS or changes the session manager.

Package `pkg-session` (required). Sources: [`user/session/dv_session.c`](../user/session/dv_session.c) (the program) and
[`kernel/addons/desk/sessrelay.c`](../kernel/addons/desk/sessrelay.c) (the kernel's half); the interface for the kernel is
[`kernel/session.h`](../kernel/session.h).

## What you see

- **The Start menu** lists every program with a `.desktop` file in `/usr/share/applications`, with its name, icon and
  category, and opens files of its types with it. A package that brings a program brings its file; the menu follows when it
  is installed or removed.
- **An update while a program is open:** its windows stay where they are, dimmed, with a spinner and "Updating...", and its
  taskbar button spins. A moment later the new version fades into the same windows with everything as it was: the same
  documents, the same place in them. Nothing else on the screen restarts.
- **A crash:** the same, with "Restarting...", and the program comes back with its last saved state.
- **A crash loop:** a program that crashes three times within ten minutes is not started again. Its windows say "*Program*
  stopped after a problem" with **Reopen** and **Use the previous version**, and a notification says the same. "Use the
  previous version" puts the version before the update back and starts it in the same windows.
- **A program that does not come back** within ten seconds leaves "*Program* did not come back" with **Reopen**.
- A DeviOS program that opens no window within ten seconds gets a "Not responding" notification; never one restarted while it had no window,
  nor one whose entry says `NoDisplay=true` or `X-DeviOS-Windowless=true` (it may run with none).

## Commands

The same program answers as `app`, `dv-open` and `xdg-open`; they talk to the running daemon on `/run/dv-session.sock`.

```
app list                     the programs that run, with their windows
app launch ID [ARG]          start a program by its id (the .desktop file's name), with a file or address
app restart ID               restart it in place
app update ID [OLD NEW]      the same, as after an update (Software calls it)
app quit ID                  ask its windows to close
app end PID [15|9]           end a process on purpose (not a crash: it is not started again; the Task Manager uses it)
app session                  the session record as JSON
app restore [FILE]           bring a saved record back
app rescan                   read the .desktop files again
dv-open FILE|URL             open with the program chosen for its kind
xdg-open FILE|URL            the same, for Linux programs
```

`dv-open` and `xdg-open` open a file with the program Settings > Programs > Open files with has for its kind, and web pages and
web addresses in the account's [default browser](settings-list.md#default-browser). With no browser installed, web addresses
get the notice "No web browser is installed: install Chrome or Firefox in Software".

**Kernel command line** (`/etc/devios/cmdline`):

| Setting | Meaning |
|---|---|
| `session.crash_max=N` | crashes that make a crash loop (default 3) |
| `session.crash_window_s=S` | within how many seconds (default 600) |
| `session.restore` or `session.restore=FILE` | bring the last session (`/var/lib/devios/session.json`), or FILE, back once the desktop is up and the first account has signed in |
| `session.settle=0` | do not wait for the start to settle before the desktop |

## For programs: the `.desktop` file

DeviOS reads the usual keys (`Type=Application`, `Name`, `Exec`, `Icon`, `Categories`, `MimeType`, `NoDisplay`, `Hidden`) and
a few of its own:

| Key | Values | Meaning |
|---|---|---|
| `X-DeviOS-Instance` | `window` (default) | one process, many windows: a second launch sends `open(ARG)` to the running process |
| | `single` | one process, one main window: a second launch brings that window up |
| | `multi` | each launch starts its own process |
| `X-DeviOS-OpenVia` | `firefox` | one per account: a web address goes to the running Firefox through its add-on "DeviOS links" ([firefox-alpine.md](firefox-alpine.md), "One Firefox") |
| `X-DeviOS-Restore` | `state` (default) | windows come back by key, with the state the program saved |
| | `relaunch` | the program is started again and restores itself (a Linux browser, for example); its windows still take the old places |
| | `none` | not restarted; a notification says it quit |
| `X-DeviOS-Extensions` | `.html .htm` | the file name endings it opens, besides `MimeType` |
| `X-DeviOS-Pinned` | `true` | shown among the Start menu's pinned programs |
| `X-DeviOS-Autostart` | `true` | started when the desktop appears, unless `autostart.conf` says otherwise ([settings-list.md](settings-list.md#etcdeviosautostartconf-programs-that-start-by-themselves)) |

The Start menu's groups are System, Accessories, Internet, Development and Settings, and Other for every other category; the
first known category in `Categories` counts.

A program is started with `WAYLAND_DISPLAY`, `XDG_RUNTIME_DIR`, `DV_APP_ID=ID`, its account's `HOME`, `USER` and `DV_SCALE`,
and `DV_RESTORE=KEY,KEY` when windows are being restored. Its standard output and error go to the kernel log as
`app ID: ...` (through `/dev/applog`).

### Restart in place, from the program's side

DeviOS's toolkit does this for its programs; a program of your own speaks the `dv_session_v1` protocol (over Wayland, through
the compositor) or `/dev/dvsession` (below).

1. Each window has a **key**, `APPID/N`. The session gives it with the window, or the program asks for a key it got in
   `DV_RESTORE`.
2. Before a restart the program gets **prepare(serial, reason)**. It writes its state to
   `/var/lib/devios/session/APPID/N.state` (one file per window key), may park open file descriptors with **keep_fd**, and
   answers **ready(serial)**.
3. The new process starts with `DV_RESTORE` holding the keys in window order. Each window it opens with one of those keys
   takes over that window, and its first frame crossfades in. File descriptors it parked come back right after it identifies
   itself.

A program that saves its state only on prepare loses what changed since its last save when it crashes; the toolkit's
programs also save at most once a second after a change.

## How it works

**Two halves.** `dv-session` runs as `dv-session --daemon`; the kernel starts it and keeps it running
([`kernel/addons/linux/svc.c`](../kernel/addons/linux/svc.c)). It decides: the programs, the windows it knows by key, the
restarts in progress, the crash history, the session record. The kernel's half (`sessrelay.c`, in the desktop add-on) does
what a ring-3 program cannot: it spawns the programs from the kernel's main loop (so every program is the session's child and
no exit status is lost), reports their ends, carries the clients of both transports, claims a waiting window for a new
toplevel by its key, keeps the parked file descriptors, and works the compositor's windows. The link between them is
`/dev/dvsessctl` (`kernel/sessctl.h`).

Without dv-session (missing, crashed, not yet up) programs still start: the kernel launches a `.desktop` file's `Exec=` itself
(with the single-instance rule only) and closes a dead program's windows. Restarts in place, crash recovery and the record
need dv-session. A restarted dv-session gets the processes, clients and windows back from the kernel; restarts that were in
progress are lost.

**A restart** (update, crash, rollback, Reopen, restore) is a group:

1. Each of the program's windows becomes a **ghost**: its last picture, dimmed, with a pill that has a spinner and a word;
   input is dropped and the pointer shows an hourglass.
2. The old process gets prepare; after ready (or 2 seconds) SIGTERM, and SIGKILL 2 seconds later.
3. When it has ended, the new process starts with `DV_RESTORE`. After a crash it starts 1 second later.
4. Each toplevel with one of the keys claims its ghost; when all are claimed the log says
   `app: restart ID OLD -> NEW windows N restored K in MS ms`. Ghosts not claimed within 10 seconds of the launch become
   "did not come back" placeholders with Reopen.

A process that ends by a signal the session did not send is a crash (`app: crash ID status 128+SIG`). The third crash within
the window shows the offer instead (`app: crash-loop ID 3 crashes in S s: offering the previous version`); "Use the previous
version" asks the package manager to roll the program's package back ([packages.md](packages.md)).

**Updates while dv-session itself is away.** The kernel restarts dv-session shortly after its own package changes, often in
the middle of an update. The kernel's half keeps the other programs' updates that arrive meanwhile (one per program, the first
"from" and the last "to", at most 32) and hands them over after dv-session's hello, so those programs are restarted in place
as if dv-session had seen the update.

**The session record** (`/var/lib/devios/session.json`, also `app session`) lists the programs and their windows with keys,
places and stacking. dv-session writes it after changes; the safe shutdown writes it once every program has saved and ended. A
start brings it back only with `session.restore` on the command line; replacing the running kernel uses the same record to
bring every program back ([core-swap.md](core-swap.md)).

**Boot jobs.** Files in `/usr/share/devios/boot-jobs.d/NAME`, brought by packages: the first line is a command, run once per
start once the desktop is up (or when the package that brings it is installed). A second line
`before-desktop [SECONDS [READY-FILE]]` makes it a job the desktop waits for (below). The Task Manager's "Starts by itself"
page lists them ([task-manager.md](task-manager.md)).

### The boot settles first

So that the desktop comes up once, on every monitor, with the USB keyboard, mouse and sound ready, the desktop waits until the
start has settled, and the [boot screen](boot-intro.md) plays on in its calm meanwhile. The parts are
[`kernel/bootsettle.h`](../kernel/bootsettle.h), dv-session's half [`user/session/settle.h`](../user/session/settle.h) and the
desktop add-on's [`kernel/addons/desk/kdisp.c`](../kernel/addons/desk/kdisp.c).

1. At its first start of a boot, dv-session writes `/tmp/.dv-boot-settling` before its hello to the kernel, then starts the
   boot jobs marked `before-desktop`. SECONDS is the job's cap (default 4, at most 15); READY-FILE is a file the job writes when
   its start is over (it may run on), else its end counts. Today only the NVIDIA package's job has the mark: it starts the card
   and lights the monitors ([multi-monitor.md](multi-monitor.md)), 8 seconds at most.
2. It waits for the USB core's first pass over the ports (`/proc/usbcore` says `first-pass done`; 4 seconds at most; no USB
   core, no wait) and for each such job.
3. Then it writes `/tmp/.dv-boot-desktop`, and the desktop add-on starts the compositor and the shell. The other boot jobs run
   when the desktop is up, as before.
4. `/tmp/.dv-boot-settled` once everything really is over. A USB sound device found during the start is started then, never
   while the card is being started ([sound-control.md](sound-control.md)).

Every wait is logged with its time (`session: the boot settles before the desktop: ...`,
`session: usbcore's first pass is done (waited N ms)`, `session: the desktop starts after N ms of settling`); a cap that runs out
says so, and the desktop starts all the same. The desktop add-on waits 16 seconds at most. Without the settling file (an older
dv-session) it waits only for dv-session's hello, 3 seconds at most.

Nothing waits a second time: a dv-session started later in the same boot (after a crash or a live update), one started more
than 60 seconds after the start, or one with `session.settle=0` waits for nothing; if the one before it stopped while waiting,
it writes the desktop file at once. All three files are in `/tmp`, which is new at every start.

### `/dev/dvsession`

The simple transport for programs that draw their own pixels without Wayland
([`kernel/addons/desk/session_dev.c`](../kernel/addons/desk/session_dev.c)). One connection per process; little-endian records
`{u32 op; u32 len; payload}` both ways. `write` takes any number of requests, split anywhere (COMMIT pixels stream straight into
the surface); `read` returns whole events and blocks up to 250 ms (with `O_NONBLOCK` not at all), then `-EAGAIN`; `poll`
reports `POLLIN` while events wait.

| Request | Payload | Event | Payload |
|---|---|---|---|
| 1 IDENTIFY | app id | 101 ASSIGN_KEY | u32 id, key[64], u32 restored |
| 2 TOPLEVEL | u32 id, i32 w, h, u32 flags (1 resizable), key[64], title[64] | 102 CONFIGURE | u32 id, i32 w, h |
| 3 COMMIT | u32 id, i32 x, y, w, h, then w*h pixels 0x00RRGGBB | 103 MOUSE | u32 id, i32 x, y, kind (1 down, 2 up, 3 move, 4 leave), button, buttons, mods, clicks |
| 4 TITLE | u32 id, title[64] | 104 KEY | u32 id, code, down, mods, ch |
| 5 DESTROY | u32 id | 105 CLOSE | u32 id |
| 6 READY | u32 serial | 106 PREPARE | u32 serial, reason[16] |
| 7 KEEP_FD | i32 fd (-1 forgets), name[32] | 107 OPEN | arg[256] |
| 8 NOTIFY | title[64], body[160], icon[16] | 108 KEPT_FD | i32 fd, name[32] |
| 9 LOG | text | 109 FOCUS | u32 id, u32 on |
| | | 110 WHEEL | u32 id, i32 x, y, dy, dx, u32 mods |

A TOPLEVEL whose key names a ghost of the same program takes the ghost's window; its size comes back in CONFIGURE.

### Log lines

```
app: launch ID pid N
app: restart ID OLD -> NEW windows N restored K in MS ms
app: crash ID status N
app: crash-loop ID N crashes in S s: offering the previous version
app: ghost "KEY" updating|restarting|placeholder
app: claim "KEY" pid N
session: saved N apps K windows
session: dv-session ready (crash loop: 3 in 600 s)
```

## Limits

- No "unsaved changes" question when a program's package is removed while it is open.
- A crash loses the parked file descriptors (the crashed process could not park them); the state from its last save is used.
- Restored windows are stacked in the order they come back; the record's stacking order is not applied yet.
- At most 32 programs and 64 windows are tracked.
