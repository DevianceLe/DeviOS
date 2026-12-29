# Architecture

- [The layers](#the-layers)
- [Which program does what](#which-program-does-what)
- [From the first instruction to the desktop](#from-the-first-instruction-to-the-desktop)
- [What happens when you press a key](#what-happens-when-you-press-a-key)
- [What is on the disk](#what-is-on-the-disk)
- [Design choices](#design-choices)
- [On a real PC](#on-a-real-pc)

The diagrams and file links on this page are the web version's ([`system/`](../system/)). The full system is built the same way, with
more parts: [On a real PC](#on-a-real-pc) says what is different, and links into [`os/`](../os/README.md).

## The layers

```mermaid
flowchart TB
  subgraph page["Web page (emulator/)"]
    html["page.html: screen, keys, mouse"]
    subgraph worker["Background worker"]
      cpu["cpu.js, machine.js: processor and memory"]
      dev["devices.js: timer, keyboard, PCI, network card"]
      net["net.js: DHCP, DNS, NTP, web server, relay"]
    end
  end
  subgraph core["Kernel, ring 0 (system/kernel/)"]
    base["Memory, tasks, processes, files, input, log"]
    mods["Add-ons: net, e1000, linux, desktop, acpi, and in kernel.bin the boot intro, panic screen, disk, keyboard"]
  end
  subgraph user["Programs, ring 3 (system/user/)"]
    comp["dv-compositor"]
    shell["dv-shell"]
    sess["dv-session"]
    netd["dv-netd"]
    apps["Files, Terminal, Browser, Editor, About, Doom"]
  end
  html <--> cpu
  cpu <--> dev
  dev <--> net
  cpu --> base
  base <--> mods
  apps -- "Wayland socket" --> comp
  shell -- "/dev/shell" --> base
  comp -- "/dev/fb, /dev/input, /dev/wm" --> base
  sess -- "/dev/dvsessctl" --> base
  netd -- "/dev/netctl" --> base
  apps -- "Linux system calls" --> mods
```

- The **emulator** is a PC with one 64-bit processor. It turns the machine code it meets into WebAssembly.
- The **kernel** is written in C and a little assembly. It uses no C library and no floating point.
- **Modules** are parts of the kernel in files of their own. They can be loaded, removed and replaced while the system runs.
- **Programs** are static ELF files. They use the system call numbers of Linux on x86-64.

## Which program does what

| Program | Source | Job |
|---|---|---|
| `kernel.bin` | [system/kernel/](../system/kernel/) | The kernel |
| `dv-compositor` | [user/comp/](../system/user/comp/) | Owns the screen. Draws the windows, their frames and the wallpaper. Is the Wayland server |
| `dv-shell` | [user/shell/](../system/user/shell/) | Desktop icons, taskbar, start menu, Alt+Tab, messages |
| `dv-session` | [user/session/](../system/user/session/) | Starts apps, remembers them, restarts them after a crash. Also the commands `app` and `dv-open` |
| `dv-netd` | [user/netd/](../system/user/netd/) | DHCP, DNS, clock settings. Sets the clock from a time server when [Internet Time](network.md#internet-time) is on |
| `devios-bootcheck` | [user/bootcheck/](../system/user/bootcheck/) | A small program that runs once at the start, as proof that programs run |
| `dvsh` | [user/term/](../system/user/term/) | The shell and most commands |
| `dvnet` | [user/net/dvnet.c](../system/user/net/dvnet.c) | The network commands, `ntpdate` too |
| `dv-term` | [user/term/term.c](../system/user/term/term.c), [term_vt.c](../system/user/term/term_vt.c) | Terminal |
| `dv-files` | [user/files/tracker.c](../system/user/files/tracker.c) | Files |
| `dv-editor` | [user/editor/editor.c](../system/user/editor/editor.c) | Editor |
| `dv-about` | [user/about/apps.c](../system/user/about/apps.c) | About DeviOS |
| `dv-browser` | [user/browser/](../system/user/browser/), [lib/net/http.c](../system/lib/net/http.c), [tls.c](../system/lib/net/tls.c) | Browser |
| `dv-doom` | [doom/](../doom/) | Doom |

Some apps have their source in `system/kernel/`, because they once ran inside the kernel. They are normal programs now. The UI
toolkit files there (`ui_*.c`) are also compiled into each app. The [Makefile](../system/Makefile) lists the sources of
every program.

The libraries for programs are in [user/libdvsys](../system/user/libdvsys/) (system calls), [user/libdvwl](../system/user/libdvwl/)
(Wayland) and [user/libdvui](../system/user/libdvui/) (the UI toolkit's link to Wayland).

## From the first instruction to the desktop

A normal PC starts from a boot sector. The emulator skips that part and does the same work itself:
[machine.js](../emulator/machine.js) puts the kernel at address `0x100000`, the disk at the top of the memory, and a small table
with the screen and memory layout where the boot sector would have left it. Then it starts the processor in 64-bit mode.

```mermaid
sequenceDiagram
  participant E as Emulator
  participant K as Kernel
  participant C as dv-compositor
  participant S as dv-shell
  participant D as dv-session
  E->>K: jump to 0x100000
  K->>K: memory, clock, log, screen, first picture
  K->>K: PCI, RAM disk, interrupts, tasks, input
  K->>K: file systems, modules (net, e1000, linux)
  K->>K: processes, shell links, apps list
  K->>C: start
  K->>S: start
  K->>D: start
  C->>K: opens /dev/fb and /dev/input
  S->>C: first desktop picture
  K->>K: fades from the start picture to the desktop
  Note over K: log line "wm: desktop up 1280x720"
```

In detail, in the order of `kern_main` in [kern.c](../system/kernel/kern.c):

1. **[pm.asm](../system/kernel/pm.asm)** is the entry. It calls `kern_main`.
2. **Memory.** `mem_init` reads the memory map and maps the first 4 GiB one to one, in 2 MiB pages.
3. **Clock, log, screen.** The time stamp counter is measured against the timer. From here on there are log lines and the boot
   animation: [intro.c](../system/kernel/intro.c) plays it, the look is the add-on `intro` ([universe.c](../system/kernel/addons/boot/universe.c)):
   a galaxy, then "DeviOS · Build" over a horizon with drops falling on the water, in the same colours on every machine (a deep blue
   sky, a gold sun). The hand-over's wave turns it into the desktop's picture, the same scene in the desktop's colour.
4. **PCI and disk.** The kernel lists the PCI devices and finds the RAM disk that the emulator left in memory.
5. **Interrupts, processors, tasks.** The old interrupt controller is set up. Other processors would start here; the emulator
   has one.
6. **Input and disks.** PS/2 keyboard and mouse, then the block devices.
7. **Files.** The RAM disk becomes `/`. `/dev`, `/tmp` and `/media` are mounted.
8. **Add-ons.** The boot ones are inside `kernel.bin`. `acpi`, `net`, `desktop`, `e1000` and `linux` come from `/lib/modules/`.
9. **Processes.** Terminals, `/bin`, and the system call layer.
10. **Desktop.** `desktop_run` ([kdisp.c](../system/kernel/addons/desk/kdisp.c)) starts the compositor, the shell, the session manager,
    the boot check and the network service. Then it stays in a loop that hands on input and runs the kernel's timers.

You can watch all this: open the page with `?log` and type `devios.log.join('\n')` in the browser's developer console, or run
`dmesg` in Terminal.

## What happens when you press a key

1. The page gets the key and sends it to the worker.
2. `devices.js` puts the scan code into the emulated keyboard controller and raises interrupt 1.
3. [ps2.c](../system/kernel/addons/boot/ps2.c) reads it. [input.c](../system/kernel/input.c) turns it into a key event with the layout, and
   repeats held keys.
4. The kernel's main loop hands the event to `/dev/input`.
5. `dv-compositor` reads it. It handles shortcuts such as Alt+F4, and sends everything else to the window in front, as a
   Wayland message.
6. In the app, the UI toolkit passes it to the text field or button. The app draws the change into shared memory and tells the
   compositor.
7. The compositor draws the changed part of the screen through `/dev/fb`.
8. The emulator copies the screen memory to the page.

## What is on the disk

[mkimg.py](../system/mkimg.py) makes the disk. The main places:

| Path | Content |
|---|---|
| `/usr/bin` | Programs and command stubs |
| `/bin` | The kernel's own commands, and links to the shell |
| `/lib/modules/<hash>/` | Kernel modules. The hash names the kernel they fit |
| `/usr/share/applications` | One `.desktop` file for each app |
| `/usr/share/fonts`, `/usr/share/icons` | Fonts and icons |
| `/usr/share/www` | Browser's start page and pictures |
| `/etc/devios` | Settings. `cmdline` has the kernel's [options](kernel.md#command-line-options) |
| `/etc/devios-release` | Name and number of the build |
| `/home/user` | Your files |
| `/tmp` | Temporary files |
| `/dev`, `/proc`, `/sys`, `/run` | [Made by the kernel](programs.md#devices) |

The disk never changes. New and changed files stay in memory, on top of it.

## Design choices

- **Linux system calls.** A program for DeviOS uses the same numbers and structures as on Linux. That makes them testable with
  known tools. It does not mean that most Linux programs run here: the emulated processor has no floating point.
- **Wayland.** Apps and the compositor speak a standard protocol, so an app doesn't depend on the compositor's inside.
- **The desktop is not in the kernel.** If the compositor or the shell crashes, the kernel starts it again. The session
  manager brings the apps back.
- **Modules with a hash.** A module only loads into a kernel that has exactly the interface it was built for.
- **A small core.** On a real PC the kernel file is a small core of a few hundred kilobytes; drivers and most other parts are add-ons that
  can be exchanged while the computer runs, and the core itself takes live patches. A restart is needed only when there is no other way.

## On a real PC

### The start

```mermaid
flowchart LR
  bios["BIOS"] --> mbr["boot.asm: the boot sector"]
  mbr --> s2["anim.asm: stage 2"]
  uefi["UEFI"] --> efi["devios.efi"]
  s2 --> k["kernel.bin: core and boot add-ons"]
  efi --> k
  k --> mods["/lib/modules: the other add-ons"]
  mods --> desk["the desktop's programs"]
```

1. **[boot.asm](../os/boot.asm)** is the boot sector. It loads stage 2.
2. **[anim.asm](../os/anim.asm)** (stage 2) picks a screen mode (1920x1080 when the firmware has it), reads the memory map, switches to 64-bit
   mode and loads the kernel file. On an installed drive it chooses between two kernels side by side, and gives a new one a single try
   ([core-slots.md](../os/docs/core-slots.md)). On a UEFI computer `devios.efi` does this part ([`boot/efi/`](../os/boot/efi/README.md)).
3. **The kernel** starts as in the web version, then starts every processor. Its file holds the core and the add-ons that the start needs
   before the drive can be read; the others come from `/lib/modules/<hash>/` on the drive: drivers for the drive, network, graphics, sound,
   USB and input, the Linux layer, power and fans, and more ([small-core.md](../os/docs/small-core.md), [addons.md](../os/docs/addons.md)).
4. **The root** is the drive DeviOS was installed on, ext4 by default, or XFS. An image started without installing runs from its own disk,
   with changes kept in memory, as the page does.
5. **The desktop** comes up as in the web version, and with it the sign-in screen when there are accounts, the sound, power and network
   services, and the update service.

### More programs

Besides the ones in the table above (all but Browser and Doom):

| Program | Job |
|---|---|
| `dv-settings` | Settings, the control panel of the whole system |
| `dv-software` | Software: updates, DeviOS's packages and Alpine's programs; also the commands `devios-update`, `pkg` and `apk` |
| `dv-tasks` | Task Manager |
| `dv-login` | The sign-in screen and the lock |
| `dv-recovery` | Recovery, when a start goes wrong |
| `dv-install` | The installer |
| `dv-build`, `cc`, `as`, `ld`, `dvmake` | Compiling on DeviOS ([programs.md](programs.md#compiling-on-devios)) |
| DeviBuilder | Apps from a sentence, with your own language model ([devibuilder.md](../os/docs/devibuilder.md)) |
| Files, Editor, Terminal, Mixer, Camera, Image Viewer, Screenshot, Disk Usage, Solitaire, Virtual Machines | [programs.md](../os/docs/programs.md) lists them all |

**Linux programs** run beside them: the add-on `linux` answers the system calls that programs built for 64-bit Linux make, so Firefox,
Chrome, Discord and Alpine Linux's catalog run unchanged, on every processor core ([linux-programs.md](../os/docs/linux-programs.md)).

### All the processors

The kernel's own work runs under one lock, which CPU 0 hands over to the other processors as soon as one of them needs it. Programs run
on the other processors, and many of their system calls (memory, futexes, clocks, local sockets, pipes) never take the lock. So CPU 0 is
left for interrupts and the main loop. [kernel.md](kernel.md#tasks-and-processors) has the overview, [smp-kernel.md](../os/docs/smp-kernel.md)
the details.

### What is on the drive

The same places as the page's disk, and more: `/etc/devios/` has every setting ([settings-list.md](../os/docs/settings-list.md)),
`/var/lib/devios/` the updater's and the session's state, `/usr/src` the source when the package `src` is installed, `/home/<account>`
each account's files, and `/usr/alpine/bin` the Alpine programs whose names DeviOS's own commands already have. The drive keeps what you change.
