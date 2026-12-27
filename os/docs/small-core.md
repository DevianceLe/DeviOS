# The small core

What is not in the core cannot force a restart, and what stays in it is fixed by a small patch while it runs. This file says
what the core is, which add-on has which hook, and how to make a live patch.

| | before | now |
|---|---|---|
| The core (kernel.bin up to its boot bundle) | 614,400 bytes | 282,624 bytes (280,884 without the padding) |
| The boot bundle behind it in the same file | 130,800 (XFS) | 324,048 (7 add-ons and the symbol table) |
| kernel.bin | 745,200 | 606,672 |

## 1. What the core keeps, and why

| Part | KB | Why it cannot leave |
|---|---|---|
| Start, CPUs, interrupts, finding PCI devices, heat failsafe (pm, kern, irq, smp, pci, handover, fanguard) | 24 | runs before any add-on can; the failsafe must work without one |
| Memory (mem, heap, vm) | 19 | every page fault goes through it |
| Tasks, programs, system call entry, terminals (proc, uentry, uxcore, tty) | 42 | the same for every switch and call. proc.c's file calls and vm.c's `mm_*` are used by linux.ko only, but they are on that path |
| Files and disks (vfs, ramfs, devfs, blk, part, ptext) | 30 | an add-on is a file: something must read it. `ptext` makes the text files in /proc |
| The add-on loader, its signature check, the export tables (module, modtrust with its crypto, bundle, kexports*) | 74 | an add-on cannot load or vouch for itself |
| The hooks (section 2) | 10 | the names the rest calls |
| Log, watchdog, panic in plain text, crash reports, the one try of a new core, the choice of Recovery (debug, panic, textscr, crashrec, ksyms, trywd, recovery) | 30 | they work when an add-on is what failed |
| Clock, input queue, random numbers, library | 17 | everything uses them |
| Boot intro's player, the picture memory, the built-in font (intro, vga, font_data) | 21 | the boot animation runs before a drive can be read; its look is the boot add-on intro.ko (`boot-intro.md`) |

`--gc-sections` is not used on purpose: a function that is in one core but not in the next would break the next patch.

## 2. The add-ons and their hooks

Every hook file has the names the rest of the kernel calls and passes each call to a table that the add-on registers.
The call goes through the module guard (`mod_call`): a crash in the add-on ends that call, not the system. With no
add-on the hook answers something harmless.

| Add-on (package) | What is in it | Hook in the core | Without it | A new version |
|---|---|---|---|---|
| acpi (mod-acpi) | switching off, the safe shutdown and its screen, the power button, /dev/dvpower | `devhook.c`, `struct power_ops` | the core's plain shutdown; a restart always works | swapped |
| swap (mod-swap) | /swapfile, low memory, which program ends when memory is full | `devhook.c`, `struct swap_ops` | no swap | swapped |
| sound (mod-sound) | /dev/snd, event sounds | `devhook.c`, `struct sound_ops` | silence | swapped |
| hwfacts (mod-hwfacts) | the firmware's facts for `hwinfo` | none (files in /sys) | the report is shorter | reloaded |
| desktop (mod-desktop) | /dev/wm, /dev/shell, /dev/fb, /dev/input, the pointer, the session, the app list, notifications | `deskhook.c`, `struct desk_ops` | the rescue screen, or back to the version before (a first start) | swapped |
| livepatch (mod-livepatch) | the live patcher | `lphook.c`, `struct livepatch_ops` | a fix waits for a restart | reloaded |
| update (mod-update) | /dev/dvupdate, the boot area, the two kernel slots, the core swap | `updhook.c`, `struct upd_ops` | works on, but takes no updates | swapped |
| linux (sys-linux) | the Linux system calls; new: /proc/devctl, the supervisor of the daemons (`svc.c`), /dev/fd | `uxcore.c`'s gates | no programs | swapped |
| install (mod-install) | the installer; loaded from install media only | none | no installing | reloaded |
| The drivers of before (e1000, rtl81xx, r8152, amdgpu, snd-hda, ath10k, usbcore, usb-hid, usb-storage, uvcvideo, vfat, nvme (`nvme.md`), sensors, powerplan) | | | that device does not work | patched, else reloaded |

**Swapped** (`MOD_F_LIVE`, `modlive.h`): the new version starts beside the old one with the old one's data, and all
calls go to it from then on; open files, sockets, sound and windows stay. For that every variable of such an add-on
stands at file level with a name of its own. RAISE `state_version` in its `*_mod.c` when a struct it keeps changes its
form, and the hook's version number when the table changes. A device file belongs to its add-on: register it with
`vfs_synth_node_mod(..., self)` in EVERY init (after a reload and a crash too), with fresh data (`mod_live_reason` 0)
after a `vfs_synth_remove`. Made with `vfs_synth_node` it has no owner, and a crash in one of its calls is then taken
for linux.ko's, which stops every program (found in dvpower, dvsnd, dvuchr, dvupdate, netctl). **A crash** within 60 s of an update brings the version
before it back; later crashes start it again, at most 3 times in 10 minutes.

**The boot bundle** (`bootmods.h`, `bundle.c`): what a start needs before the drive can be read, or when it cannot be:
`panic ata ahci ps2 mediafs xfs ext4 rescue intro` (intro: the boot screen's look, `boot-intro.md`), and `ksyms`, the symbol table (data). They are add-ons in the file kernel.bin,
behind the core. The list is `BOOT_MODULES` (`kernel/mk/lead-modules.mk`) and the same names in `kernel/bootmods.asm`.
They cannot be reloaded (`MOD_F_STAYS`); a live patch changes them while they run. A release that changes nothing but
them is no new core.

**Order at a start** (`module.c`): panic, ata, ps2, ahci each at its moment; mediafs, xfs, ext4, rescue before the root is
mounted; then `load_parts`: acpi, swap, sound, hwfacts, net, desktop, livepatch, update; then the drivers for the
devices found; then linux. No add-on needs one that comes later. install needs update, the USB drivers need usbcore:
the loader brings what a file names in `depends`. A damaged or missing file gives way to Recovery's kept copy.

**Who calls whom.** acpi.ko's shutdown asks the desktop, the updater and the boot slots, always through the core's
hooks, never each other's names. Calls may nest (the updater asks the patcher, which calls the updater's hook to write
down the core's new state); no hook takes a lock that the way back needs.

**One new core at a time.** A core that does not start gives way to the one before it, and the way back takes out the
LAST update only. So the updater holds the next release back while a new core waits for its restart, and while a started
one is not confirmed (60 s after the desktop); in automatic mode it goes in right after that (`core_first()` in update.c,
the log says "is held back"). A way back that a power cut ended is taken up again at the next start (`upd_try_left()`
in pkg.c: the slot still says "failed"). A core that came back keeps its own set in `/lib/modules/core-<id>/` unless the
installed add-ons are of its release. All of this is in dv-software, which a release brings first, so it also guards
the update from an older build.

## 3. Commands

The kernel has no commands. `/usr/bin/<name>` starts `/usr/bin/dvsys` (`user/sys/`, package pkg-sys), which reads text
files in /proc (`ptext.h`) and writes to command files. An add-on's own command (gpuinfo, sensors, lights, wifi,
lsusb, lptest) is a file `/proc/cmd/NAME` that the add-on makes. A new command: its main in `user/sys/<area>.c`, a line
in `cmds.h`, its name in `mk/sys.mk`.

## 4. How to make a live patch

Nothing to do for most fixes: change the code, build, publish on your own update feed. The build tool (`user/build/dvpatch.c`) compares each function with the running
build's, makes `core-patch.dvlp` for the core and one file for each add-on that is patched, and the updater puts them in.

1. **Write the fix.** New functions, new variables, new texts are fine. A struct, an enum value or a variable of
   running data must keep its form: put new data into a new variable.
2. **Say it where the build cannot know** (`livepatch.h`):
   `DV_NEWVAL(var)` a new start value; `DV_ATPATCH(var) {...}` code for the stop; `DV_INUSE_OK(fn, "r189: what")` a
   function some program always waits in; `DV_LAYOUT_OK("...")` a changed form that is harmless.
3. **Look at the answer of the dry build:** `core-patch.txt` and `mod-patch.txt`  in the build's output
   say how many functions, or why there is no patch. "none it is swapped while it runs" is right for swapped add-ons.
4. **Try it:** `devios-update` before the install says "The core changes while the computer runs: no restart", or why
   not. Afterwards `livepatch status -v` lists what is patched. The next start runs the new files with no patches.

**Endless loops** stay the old code until a restart, so each is one line around a body that can be patched:
`kloop_step` > `kloop_work`, `ap_main` > `ap_round`, `ux_thread_loop` > `thread_round`, `wd_main` > `wd_round`
(watchdog), `xfsd` > `xfsd_round`. Do the same with a new one. `ap_round` and `wd_round` are in use at nearly every stop:
a change of them needs `DV_INUSE_OK`, and the build says so.

**A restart is still needed for:** `KABI_HASH` (kexports.h and the headers it covers; new exports go into
`kexports_add.c`), assembly and the linker script, a changed form of running data, and going back from a patched core.

## 5. To take another part out

Copy `nethook.c`/`net_mod.c` (or `devhook.c`/`swap_mod.c` for one that is swapped): a table of functions, a hook file
with the old names, `kernel/mk/lead-modules.mk` (`LM_MODULES`, `LM_SRC_`, `LM_DEPS_`), `pkg/mod-<name>.pkg`
(`required = 1` when the desktop needs it), its place in `load_parts`, and in `recovery.c`'s `need[]` and
`rec_pkg.c`'s `kept_mods[]` when Recovery needs it. `tools/lkimports.py` stops the build when it uses a name that no
export table has. The file must also fit the install medium's list (`tools/mkmanifest.py`, 128 entries).

## 6. Known limits

- Without acpi.ko nobody asks about unsaved work, and only the core's heat failsafe is left.
- A crash in what moves memory pages (swap.ko), in the disk's driver or in XFS stops the system with a saved report.
- An add-on of the boot bundle changes by a patch or at the next start, never by a reload.
- After going back to an older release its core has no build id in the slot list (`fnv-...` instead).
- Live updates are not held back, and neither is a core that the quick swap put in (virtual machines). When the newest
  core then fails its first start from a switched-off machine, DeviOS comes back with its own add-ons and the programs
  of the last release but one, until the next release with a new core; `core: running rNNN` in the log is the installed
  release's number then.
