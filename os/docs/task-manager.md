# The Task Manager

The Task Manager shows what runs, how hard the computer works, which programs start by themselves and the services, and it
ends a program that hangs. This document is for people who use it and for developers who want to know where its numbers
come from.

`dv-tasks`, package `app-tasks` (installed by default), app id `tasks`. Sources in [`user/tasks/`](../user/tasks/)
([`tasks.h`](../user/tasks/tasks.h) says which file does what).

## Opening it

- **Start menu** > System > Task Manager
- <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>Esc</kbd>, whatever program has the keyboard
- a **right click on the taskbar**

Keys inside: <kbd>Ctrl</kbd>+<kbd>1</kbd> to <kbd>4</kbd> or <kbd>Ctrl</kbd>+<kbd>Tab</kbd> switch pages, <kbd>Ctrl</kbd>+<kbd>F</kbd>
searches, the arrows move, <kbd>Enter</kbd> shows the program's window, <kbd>Delete</kbd> ends it, <kbd>F5</kbd> looks again now.

## The pages

### Programs

Every program with its processor share, memory and threads; a click on a column header sorts by it. A program's processes
and windows (titles, minimised, in front, not answering) unfold under it (the arrow, <kbd>Right</kbd>, or a double click). The
list has three parts: programs, what runs in the background, and parts of DeviOS. The search finds program names, process
names and window titles.

A process belongs to its parent's program, unless the session manager started it as a program of its own, it is a part of
the system, a terminal started it, or it has windows of another program (a game started by its launcher).

- **End task** (a program with windows) asks its windows to close, as their close button does. A program without windows
  gets SIGTERM, all its processes. **End** ends one process. A program still there after five seconds gets a question, and
  only "End it now" kills it. **End at once** asks, then kills.
- A program that does not answer its window's ping for five seconds is marked **Not answering**. A window row has
  **Close this window**.
- A program the session manager started is ended through `app end PID`, so that the session manager does not take the end
  for a crash and start it again ([session.md](session.md)).
- **Parts of DeviOS** are listed in `parts[]` in [`t_progs.c`](../user/tasks/t_progs.c). Updates, the installer and
  Recovery are never ended from here: ending them half way could leave DeviOS broken. The compositor, the taskbar, the
  session manager, the sound, power and network services, and DeviBuilder's keeper end only after a plain warning of what
  stops. The taskbar is restarted with `app restart dvshell`; a service the kernel keeps running is restarted (below).

### Performance

A point a second over the last five minutes: the processor and each core, memory, swap, the network (all interfaces but
`lo`), the graphics chip, temperatures and fans; and each drive with how full it is. The pointer over a graph shows the value
at that moment. What this computer does not have is named at the end of the page.

- **Radeon:** how often its graphics engine is busy, ten looks a second (`GRBM_STATUS`, as `radeontop` reads it), and its
  memory.
- **Intel:** the pictures it puts on the screen each second (flips and blitter frames from `/proc/intelgfx`); the Intel
  driver has no 3D engine whose load could be shown ([intel-driver.md](intel-driver.md)).
- **Drives** have no graph: the kernel does not count what goes to a drive.

### Starts by itself

The programs the taskbar opens after the desktop is up, each with a switch. They are kept in
`/etc/devios/autostart.conf` (`ID=on|off`), the same file Settings > Programs writes ([settings-list.md](settings-list.md#etcdeviosautostartconf-programs-that-start-by-themselves)).
Below them: what DeviOS runs once at each start (the boot jobs in `/usr/share/devios/boot-jobs.d/`, which come and go with
their packages) and whether each still runs.

### Services

The daemons the kernel keeps running (dv-session, dv-sound, dv-power; [`kernel/addons/linux/svc.c`](../kernel/addons/linux/svc.c))
and the network add-on's (dv-netd, dv-wifi), with **Start**, **Stop** and **Restart**. Each asks first, with the part's
warning.

- With `/proc/svc` (the Linux layer has it): Stop keeps the service down until Start or the next start of the computer;
  Restart and Stop do not count as failures.
- Without it: only Restart, by ending the process, which the kernel starts again. That counts as a failure, and three
  failures in ten minutes make the kernel go back to the service's previous version. So the Task Manager allows two such
  restarts in ten minutes (`/run/dv-tasks.restarts`) and says when the next one may be.

## Where the numbers come from

Nothing in the Task Manager changes the kernel: every number comes from what `/proc` already has. A thread
([`t_sample.c`](../user/tasks/t_sample.c)) reads it once a second.

| Number | Source |
|---|---|
| processes | `/proc/procs`; the program file from `/proc/PID/exe`; Firefox's process roles from `/proc/PID/task/PID/comm` |
| processor share and threads of a program | `/proc/PID/stat` (all its threads; threads that already ended are not counted) |
| memory of a program | `Pss` + `Swap` of `/proc/PID/smaps_rollup`, every five seconds (shared pages divided between their users) |
| processors, memory, swap | `/proc/stat`, `/proc/meminfo` |
| network | `/proc/net/dev` |
| drives | `/proc/disks`, and `statfs` of what is mounted, every ten seconds |
| temperatures, fans | `/sys/class/hwmon/hwmon0` (every `fanN_input` with its `fanN_label`: all are listed, the first two drawn); the fan mode from `/proc/sensors` ([fans.md](fans.md)) |
| the session's programs | dv-session's `app list` |
| windows, titles, who answers | the compositor's `dv_tasks_v1` protocol ([`user/comp/wl_tasks.h`](../user/comp/wl_tasks.h)), offered to `/usr/bin/dv-tasks` only |
| services | `/proc/svc`, else the process list |

Without `dv_tasks_v1` (an older compositor) the Programs page counts windows from the session's list, shows no titles, and
End task asks the session manager to close a program's windows (`app quit ID`).

The parts it needs elsewhere: `wl_tasks.h`, `wl_server.c` and `wm.c` in dv-compositor (the protocol, the ping,
<kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>Esc</kbd>); `app end PID [15|9]` in dv-session; the right click in the taskbar
(`user/shell/sh_taskbar.c`); `/proc/svc` in the Linux layer. The Task Manager works without the last one.

All its tables are static, so with no memory left it still lists and ends programs. Its icon is drawn by
[`tools/mktaskicon.py`](../tools/mktaskicon.py).

## Limits

- At most 256 processes are listed (`/proc/procs` gives no more).
- No disk activity graph.
- Memory of a program is refreshed every five seconds, not every second.
