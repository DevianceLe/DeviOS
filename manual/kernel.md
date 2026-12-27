# The kernel

The kernel is in [system/kernel/](../system/kernel/). It is C with a little assembly, for 64-bit x86. It uses no C library, and only
whole numbers: the compiler gets `-mgeneral-regs-only`. The start of each file says what the file does.

- [Memory](#memory)
- [Tasks and processors](#tasks-and-processors)
- [Processes](#processes)
- [Interrupts](#interrupts)
- [Disks and file systems](#disks-and-file-systems)
- [Modules](#modules)
- [Input](#input)
- [Display](#display)
- [Services](#services)
- [The log](#the-log)
- [The panic screen](#the-panic-screen)
- [Command line options](#command-line-options)

## Memory

| Part | Source | How it works |
|---|---|---|
| Physical memory | [mem.c](../system/kernel/mem.c) | Maps the first 4 GiB one to one in 2 MiB pages. Hands out large pieces, below and above 4 GiB |
| Kernel heap | [heap.c](../system/kernel/heap.c) | `kmalloc`. Takes 32 MiB pieces. Small objects up to 2 KiB come from size classes, larger ones are runs of pages. A separate 16 MiB pool is for hardware that reads memory itself |
| Program memory | [vm.c](../system/kernel/vm.c) | Address spaces, pages on demand, copy on write after `fork`, mapped files |
| Swap | an add-on of the full system ([`os/`](../os)), not in the page | Without swap and without free memory, a program in the background is ended |

A program owns the lower half of the address space, up to `0x0000800000000000`. Its stack can grow to 8 MiB. The kernel keeps a
reserve of memory that programs don't get: 96 MB.

The desktop warns "Memory is low" when free memory, file cache and free swap together fall under 384 MiB, or under a tenth of
the total if that is more. It warns again only after a minute.

The kernel does not use the processor's protections against running data as code (NX) or against touching program memory by
mistake (SMEP, SMAP).

## Tasks and processors

[task.c](../system/kernel/task.c) has the kernel's own threads.

- They are **cooperative**: a task runs until it waits or gives up its turn. Its stack is 64 KiB by default, with a guard value
  at the end.
- Task 0 is the main loop. In each round it runs the pollers, the timers that are due, and then every ready task once.
- `task_offload` gives a calculation to another processor.

[smp.c](../system/kernel/smp.c) starts up to 32 processors. On a PC, programs run on the other processors in slices of 10 ms.
Two waiting lines keep short jobs quick: threads that used a lot of time lately wait in the second. The emulator has one
processor, so there everything shares it.

## Processes

| Part | Source |
|---|---|
| Process table, files, signals, the kernel's own commands | [proc.c](../system/kernel/proc.c) |
| Entering programs, system call entry, scheduling threads | [uentry.c](../system/kernel/uentry.c) |
| ELF files | [elf.c](../system/kernel/addons/linux/elf.c) |
| System calls | [linux.c](../system/kernel/addons/linux/linux.c), [linux_fs.c](../system/kernel/addons/linux/linux_fs.c), [ux_event.c](../system/kernel/addons/linux/ux_event.c), [ux_sock.c](../system/kernel/addons/linux/ux_sock.c), [ux_memfd.c](../system/kernel/addons/linux/ux_memfd.c) |
| Terminals | [tty.c](../system/kernel/tty.c) |

- A process can have 256 open files.
- Programs are 64-bit ELF files, at a fixed address or position-independent.
- A program that makes a mistake, such as touching memory it doesn't have, gets a signal and ends. The kernel goes on.
- Permissions are stored but not checked. Every program has full rights.

The system calls are part of the module `linux`. [programs.md](programs.md#system-calls) lists them.

## Interrupts

| Vectors | Use |
|---|---|
| `0x00` to `0x1F` | Processor errors. In a program: a signal. In a module: the module is stopped. In the kernel: a panic |
| `0x20` to `0x2F` | The classic interrupt lines of the 8259 controller: timer 0, keyboard 1, mouse 12, network card 11 |
| `0x40`, `0x41` | Wakes another processor; the watchdog's timer |
| `0x50` to `0x5F` | Message interrupts (MSI) of PCI devices |

The kernel runs with interrupts off. Only the idle loop opens them, with `sti; hlt`. An interrupt only wakes the main loop or marks
work; the work itself runs in a task or poller. [irq.c](../system/kernel/irq.c) has the shared part. `irqstat` shows the
counts.

## Disks and file systems

[blk.c](../system/kernel/blk.c) is the disk layer. Every disk starts read-only; a mount must ask for permission to write.
[part.c](../system/kernel/part.c) reads MBR and GPT partitions. [ata.c](../system/kernel/addons/disk/ata.c) is the driver; in the browser it
finds one disk, `ram0`, in memory, which the page hands over.

[vfs.c](../system/kernel/vfs.c) joins the file systems into one tree:

| File system | Source | Use |
|---|---|---|
| Media | [mediafs.c](../system/kernel/addons/disk/mediafs.c) | The root here. Reads a list of files from the disk at sector 4000000. Changes stay in memory on top |
| `tmpfs` | [ramfs.c](../system/kernel/ramfs.c) | Files in memory: `/tmp`, `/media` |
| Devices | [devfs.c](../system/kernel/devfs.c) | `/dev` |

`/proc`, `/sys` and `/run` are made by the kernel from its own state. There are no hard links. The file systems of real drives (XFS,
ext4, FAT, NTFS) are add-ons of the full system in [`os/`](../os); the page has no drive, so they are not in it.

## Modules

A module (an add-on) is a kernel part in a file of its own, `NAME.ko`, in [kernel/addons/](../system/kernel/addons/). The loader is [module.c](../system/kernel/module.c), the interface is
[module.h](../system/kernel/module.h).

| Module | Source | Content |
|---|---|---|
| `panic`, `ata`, `ps2`, `mediafs`, `rescue`, `intro` | [addons/boot/](../system/kernel/addons/boot/), [addons/disk/](../system/kernel/addons/disk/) | The panic screen, the disk in memory, keyboard and mouse, the root file system, the rescue console and the boot animation. Inside `kernel.bin`: the start needs them before there are files |
| `net` | [net_mod.c](../system/kernel/addons/net/net_mod.c) | IP, TCP, UDP, sockets |
| `e1000` | [e1000.c](../system/kernel/addons/net/e1000.c) | Driver for Intel gigabit cards |
| `linux` | [linux_mod.c](../system/kernel/addons/linux/linux_mod.c) | System calls, sockets, events, shared memory |
| `desktop` | [desk_mod.c](../system/kernel/addons/desk/desk_mod.c) | The kernel's half of the desktop: the screen, the pointer, the links to the compositor, the shell and the session |
| `acpi` | [acpi_mod.c](../system/kernel/addons/power/acpi_mod.c) | Switching off and restarting |

**The hash.** The files are in `/lib/modules/<hash>/`. The hash is calculated from the kernel functions that modules may use, and the
types these need. [kabi.py](../system/tools/kabi.py) makes it. A module with another hash is refused. When you change that
interface, build the modules again (`make` does it).

- [kexports.c](../system/kernel/kexports.c) lists the functions that count for the hash.
- `kexports_add.c` and `kexports_ux.c` list later ones, which don't change it.

**At the start** the kernel loads the drivers whose PCI numbers match a device. By hand: `modlist`, `modinfo`, `modload`, `modunload`,
`modreload` ([reference](terminal.md#commands-kernel-and-hardware)).

**Reloading.** `modreload net` replaces the running network code and keeps the open connections. The old version saves its state, the
new one takes it over. In the emulator this takes a few milliseconds.

**Crashes.** Calls into a module are guarded. If a module crashes, the kernel unloads it and loads it again after a second, at
most 3 times in 10 minutes. If it crashes within a minute of a reload, the version before comes back.

### A small module

Save this as `system/kernel/addons/hello/hello_mod.c`:

```c
#include "module.h"
#include "debug.h"

static int hello_init(struct module *self)
{
    (void)self;
    klog(KLOG_NOTICE, "hello: loaded");
    return 0;
}

static void hello_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    klog(KLOG_NOTICE, "hello: gone");
}

MOD_INFO_BEGIN("hello", "1.0", "Says hello")
    .init = hello_init,
    .exit = hello_exit,
MOD_INFO_END
```

Add it in two places:

- [system/Makefile](../system/Makefile): a rule like the other add-ons' (the indented line starts with a tab), and `kernel/mod/hello.ko` at the
  end of the line that starts with `kernel/mod/outputs.txt:`

  ```make
  kernel/mod/hello.ko: kernel/addons/hello/hello_mod.c $(HDRS)
  	@mkdir -p kernel/mod
  	cd kernel && $(CC) $(K) $(M) -c addons/hello/hello_mod.c -o mod/hello.ko
  ```

- [system/mkimg.py](../system/mkimg.py): add `hello` to the list `MODS`

Build with `make -C system page`, start it, and try:

```sh
modload hello
modunload hello
dmesg | grep hello:
```

A driver also has `.npci`, `.pci`, `.probe` and `.remove`. [e1000.c](../system/kernel/addons/net/e1000.c) is a complete example.

## Input

[ps2.c](../system/kernel/addons/boot/ps2.c) reads the keyboard and mouse. [input.c](../system/kernel/input.c) turns everything into one kind of
event, with USB key codes. It holds the keyboard layout (only `us`) and repeats held keys: after 500 ms, 25 times a second,
unless `/etc/devios/input.conf` says otherwise.

The queue has room for 512 events. A letter needs two, a capital four. The web page sends pasted text in small
portions, so that it fits.

[devin.c](../system/kernel/addons/desk/devin.c) passes the events to the compositor through `/dev/input`.

## Display

[vga.c](../system/kernel/vga.c) knows the screen: a block of memory with 32 bits for each pixel.
[devfb.c](../system/kernel/addons/desk/devfb.c) is `/dev/fb`. The compositor maps the screen through it and tells it which parts changed.
[kcursor.c](../system/kernel/addons/desk/kcursor.c) draws the mouse pointer, so it moves even when the compositor is busy.

[kdisp.c](../system/kernel/addons/desk/kdisp.c) looks after the compositor. If it isn't up after 20 seconds, or ends too often (3 restarts in a
minute), the kernel shows the rescue screen ([rescue.c](../system/kernel/addons/boot/rescue.c)): the last log lines and a shell. Ctrl+Alt+Shift+T
shows it at any time. If even the shell can't start, it has a few commands of its own: `help`, `ls`, `cat`, `dmesg`,
`ps`, `kill`, `desktop`, `sh`, `reboot`, `poweroff`.

F8 during the start asks for Recovery. That app is not on this disk, so you get the rescue screen.

## Services

[svc.c](../system/kernel/addons/linux/svc.c) keeps the background programs running. One that ends starts again after 1 second; the wait doubles
up to 60 seconds. If its file changes while it runs, it is ended and started again.

## The log

`klog(level, ...)` writes a line. It goes to three places:

- a ring of 256 KiB and 8192 lines in memory: `dmesg`, `/proc/kmsg`
- the serial port. The page collects it with [`?log`](emulator.md#page-address-options)
- the panic and rescue screens

| Level | Name | | Level | Name |
|---|---|---|---|---|
| 0 | emergency | | 4 | warning |
| 1 | alert | | 5 | notice |
| 2 | critical | | 6 | information |
| 3 | error | | 7 | debug |

`dmesg -n 7` or `loglevel=7` sends debug lines to the serial port too. Lines look like this, with the seconds since the start in
front:

```
[    3.333] wm: desktop up 1280x720 (dv-compositor pid 2)
```

A program can write a line itself: `echo "<5>hello" > /dev/kmsg`. Lines of apps start with `app NAME:`.

**Symbols.** The kernel is linked twice. The second time it contains a table of its functions, so crash reports show names. `ksym NAME`
looks one up.

**Watchdog.** On a PC with several processors, one of them checks that the main loop still runs, and causes a panic after 10 seconds
of silence. With one processor it is off.

## The panic screen

A panic is an error that the kernel can't go on from ([panic.c](../system/kernel/panic.c)). It writes a report to the log, from
`kernel: PANIC: ...` to `kernel: PANIC: end of report`. The screen shows what happened, where, the functions that led there, the last
log lines and a countdown. After 30 seconds the computer restarts.

To see one, build a debug kernel:

```bash
make -C system clean
make -C system -j8 page OPT="-Os -fno-tree-loop-distribute-patterns -DDEBUG"
```

Then type `debug panic` in Terminal. The other kinds are `pagefault`, `gpf`, `divzero`, `overflow`, `hang` and `assert`. Ctrl+Alt+Shift+F12
does it too. Run `make clean` again before you build a normal kernel.

## Command line options

The kernel reads options from `/etc/devios/cmdline` on the disk. [mkimg.py](../system/mkimg.py) writes that file; its content is

```
loglevel=6
```

unless you set `WEB_CMDLINE` when you build: see [building.md](building.md#kernel-options).

> **The file is read when the desktop is already up.** Options that are needed earlier have no effect from there. On other machines
> the kernel can get its options from the start, through QEMU's `fw_cfg` entry `opt/devios/cmdline`. The emulator doesn't have that.

`cat /proc/cmdline` shows the options.

### Options that work from the file

| Option | Default | Meaning |
|---|---|---|
| `loglevel=N` | 6 | Lines up to this [level](#the-log) go to the serial port |
| `apps.autostart=ID,ID` | none | Opens these apps, for example `terminal,editor` |
| `ui.open=ID,ID` | none | The same, by the kernel |
| `term.shell=PATH` | the user's shell | The program that Terminal runs |
| `net.static=ADDR` | none | A fixed address instead of DHCP. With it: `net.mask` (255.255.255.0), `net.gw`, `net.dns`, `net.static.if=NAME` |
| `net.dhcp` | off | Asks for an address again when the desktop is up |
| `selftest=NAME,...` or `all` | none | Runs built-in tests. In this edition `rng` passes; `apk` needs files that are not on the disk |
| `panic.reboot_s=N` | 30 | Seconds until the restart after a panic, 0 to 3600 |
| `panic=hold` | off | No restart after a panic |

### Options that are read earlier

These exist in the source, and need `fw_cfg` or a change of the default in the code:

| Area | Options (default) |
|---|---|
| Memory | `vm.reserve_mb` (96), `swap=PATH` (`/swapfile`, if there is one) or `swap=off` |
| Processors | `smp.tasks` (1), `smp.progs` (1), `sched.queues` (2), `watchdog` in ms (10000), `watchdog.alone` (0) |
| Modules | `modules=off`, `modules.load=NAME,...`, `modules.deny`, `modules.blacklist`, `module.unsigned` (0) |
| Network | `net.nowait`, `netd` (1), `e1000.noirq` |
| Programs | `linux.vdso` (1), `linux.fcache` (1), `linux.trace_open` (0), `proc.tee` |
| Desktop | `ui.theme`, `ui.noanim`, `ui.anim_scale` (1), `intro.hold`, `shell.fb` (0), `rescue.builtin`, `wl.run`, `browser.open=URL` |
| Session | `session.restore`, `session.crash_max` (3), `session.crash_window_s` (600), `session.ghost_hold_ms` (0) |
| Compositor | `comp.bands`, `wl.debug` (0), `wl.log_titles` (0), `wm.statlog` (0), `wm.worker_present` (0) |
| Tests | `debug.trigger=KIND` (debug kernels) |

More options belong to parts that have nothing to do here: `ahci.*`, `sensors.*`, `sound.*`, `crashrec*`, `coreswap*`, `bootslot.*`,
`livepatch.*`, `trywd.s`, `update.*`.
