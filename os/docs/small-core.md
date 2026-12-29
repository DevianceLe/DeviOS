# The small core

DeviOS's kernel is a small core and a set of add-ons. What is not in the core can be exchanged while the computer runs, so it never forces a
restart; what stays in the core is fixed by a live patch while it runs. **Read this first if you want to change the kernel:** it says what the
core keeps, which add-on hangs on which hook, and how to write a change that goes in live.

More about the loader and its commands: [addons](addons.md). Live patches and the quick core swap in depth: [core-swap](core-swap.md). The two
kernels on a drive: [core-slots](core-slots.md). The rules for kernel code: [kernel-conventions](kernel-conventions.md).

## The pieces in the kernel file

`kernel.bin` has two parts, one after the other:

| Part | What it is |
|---|---|
| The core | everything in `kernel/*.c` and `kernel/pm.asm` that `mk/kernel.mk` (`R3_KOBJS`) and the Makefile (`KOBJS`) list. A few hundred kilobytes |
| The boot bundle | the add-ons a start needs before the drive can be read, and the core's symbol table, packed by `kernel/bootmods.asm` behind the core (see below) |

Every other add-on is a file `/lib/modules/<KABI_HASH>/<name>.ko` on the drive. `KABI_HASH` names the interface between core and add-ons (see
"What needs a restart").

## What the core keeps, and why

| Part | Files in `kernel/` | Why it cannot leave |
|---|---|---|
| Start, CPUs, interrupts, PCI, the heat failsafe | `pm.asm`, `kern.c`, `smp.c`, `irq.c`, `pci.c`, `handover.c`, `fanguard.c` | runs before any add-on can; the failsafe must work without one |
| Memory | `mem.c`, `heap.c`, `vm.c` | every page fault goes through it |
| Tasks, programs, the system call entry, terminals | `task.c`, `proc.c`, `uentry.c`, `uxcore.c`, `tty.c` | on the path of every switch and every call. Some of `proc.c` and `vm.c` is used by linux.ko only, but it is on that path |
| Files and disks | `vfs.c`, `ramfs.c`, `devfs.c`, `blk.c`, `part.c`, `ptext.c`, `install.c` | an add-on is a file: something must read it. `ptext.c` makes the text files in `/proc` |
| The add-on loader, its signature check, the export tables | `module.c`, `modtrust.c` (with `crypto_*.c`, `asn1.c`), `bundle.c`, `kexports.c`, `kexports_add.c`, `kexports_ux.c` | an add-on cannot load or vouch for itself |
| The hooks | `devhook.c`, `nethook.c`, `deskhook.c`, `updhook.c`, `lphook.c`, `rescuehook.c` | the names the rest of the kernel calls |
| Log, watchdog, panic in plain text, crash reports, a new core's one try, the choice of Recovery | `debug.c`, `panic.c`, `textscr.c`, `crashrec.c`, `ksyms.c`, `trywd.c`, `recovery.c` | they must work when an add-on is what failed |
| Clock, input queue, random numbers, the library | `clock.c`, `input.c`, `rng.c`, `rngdev.c`, `klib.c` | everything uses them |
| The boot intro's player, the picture memory, the built-in font | `intro.c`, `vga.c`, `font_data.c` | the boot animation runs before a drive can be read. Its look is the boot add-on intro.ko ([boot-intro](boot-intro.md)) |

The core is linked without `--gc-sections` on purpose: a function that is in one core but missing from the next would break the next patch.

## The add-ons and their hooks

A hook file in the core has the names that the rest of the kernel calls, and passes each call to a table of functions that the add-on registers.
Each call goes through the module guard (`mod_call` in `kernel/module.c`): a crash in the add-on ends that call, not the system. With no add-on
the hook answers something harmless.

| Add-on (package) | What is in it | Hook in the core | Without it | A new version is |
|---|---|---|---|---|
| acpi (mod-acpi) | switching off (ACPI S5, with the firmware's AML run first), the safe shutdown and its screen, the power button, `/dev/dvpower` | `devhook.c`, `struct power_ops` | the core's plain shutdown; a restart always works | swapped |
| swap (mod-swap) | `/swapfile`, the low-memory notice, which program ends when memory is full | `devhook.c`, `struct swap_ops` | no swap | swapped |
| sound (mod-sound) | `/dev/snd`, event sounds, devices served by programs | `devhook.c`, `struct sound_ops` | silence | swapped |
| hwfacts (mod-hwfacts) | the firmware's facts for `hwinfo` | none (files in `/sys`) | a shorter report | reloaded |
| net (mod-net) | IP, TCP, UDP, sockets, the bridge for virtual machines, VPN tunnels, dv-netd's channel | `nethook.c`, `struct net_ops` (`netmod.h`) | no network | swapped |
| desktop (mod-desktop) | `/dev/wm`, `/dev/shell`, `/dev/fb`, `/dev/input`, the pointer, the session, the app list, notifications | `deskhook.c`, `struct desk_ops` (`deskmod.h`) | the rescue screen, whose shell can run `modload desktop` | swapped |
| livepatch (mod-livepatch) | the live patcher | `lphook.c`, `struct livepatch_ops` (`livepatch.h`) | a fix waits for a restart | reloaded |
| update (mod-update) | `/dev/dvupdate`, the boot area, the two kernel slots, the core swap | `updhook.c`, `struct upd_ops` (`updmod.h`) | works on, but takes no updates | swapped |
| linux (sys-linux) | the Linux system calls, ELF loading, sockets, epoll, `/proc/devctl`, the supervisor of the services (`svc.c`), [the fence](fence.md) | `uxcore.c`, `struct uxmod_ops` (`uxmod.h`) | no programs | swapped |
| install (mod-install) | the installer's kernel half; only install media load it | `install.c`, `struct install_ops` | no installing | reloaded |
| selfbuild (mod-selfbuild) | starts the build tool for `selfbuild=` on the command line ([selfbuild](selfbuild.md)) | `debug.c` loads it | says so in the log | reloaded |
| kvm (mod-kvm) | `/dev/kvm` ([kvm](kvm.md)); Virtual Machines loads it | none | no hardware virtualization | waits until no machine runs |
| The drivers | network cards, sound, graphics, Wi-Fi, USB, Bluetooth, NVMe, NTFS, SMB shares, touchpads, sensors and more ([addons](addons.md) lists them) | register with the core's tables (`netp_attach`, `sound_attach`, `vga_attach`, ...) | that device does not work | patched, else reloaded |

The NVIDIA add-on is not built from `kernel/mk/lead-modules.mk`; it comes with its own package ([nvidia](nvidia.md)).

### Swapped add-ons

An add-on whose `mod_info.flags` has `MOD_F_LIVE` (`kernel/modlive.h`) is swapped while it runs: the new version is linked against the running
version's data and all calls go to it from then on. Open files, sockets, sound and windows stay. How that works:

- Every variable of such an add-on stands at file level with a name of its own. Each is a section of its own (`-fdata-sections`), and the new
  version uses the running one's section where name and size match. New variables start from the file.
- **Raise `state_version`** in its `*_mod.c` when a struct it keeps in memory changes its form. A version with a new `state_version`, or a
  variable whose size changed, waits until the add-on is idle (or the next start) and starts with fresh data.
- **Raise the hook's version** (`DEVHOOK_VERSION`, `NETMOD_VERSION`, `DESKMOD_VERSION`, `UPDMOD_VERSION`) when its table changes. A core and an
  add-on with different versions refuse each other.
- **A device file belongs to its add-on.** Register it with `vfs_synth_node_mod(..., self)` in every init, also after a reload and after a crash,
  and with fresh data (`mod_live_reason()` is 0) after a `vfs_synth_remove`. A node made with plain `vfs_synth_node` has no owner: a crash in one
  of its calls is then taken for linux.ko's, which stops every program.
- An instance that ran is never freed: open files and hooks may still point at its code.

**A crash** within 60 seconds of an update brings the version before back. Later crashes start the same version again after a second, at most 3
times in 10 minutes; a fourth leaves it out.

### The boot bundle

What a start needs before the drive can be read, or when it cannot be read: `panic ata ahci ps2 mediafs xfs ext4 rescue intro`, and `ksyms`, the
core's symbol table (data, not an add-on). The list is `BOOT_MODULES` in `kernel/mk/lead-modules.mk`, and `kernel/bootmods.asm` has the same
names. `kernel/bootmods.h` describes the archive's format.

- They are part of the core's image, so they are trusted as the core is.
- They cannot be reloaded (`MOD_F_STAYS`). A live patch changes them while they run; otherwise a new version comes with the next start.
- A release that changes nothing but them is no new core: the core's bytes before the archive stay the same.

### Order at a start

1. `panic`, `ata`, `ps2` and `ahci`, each at its moment (`mod_boot_load`); `mediafs`, `xfs`, `ext4`, `rescue` and `intro` before the root is
   mounted (`mod_boot_init`).
2. `load_parts()` in `module.c`: acpi, swap, sound, hwfacts, net, desktop, livepatch, update. The log says what this start lacks when one
   is missing.
3. The drivers for the devices found, from `/lib/modules/<KABI_HASH>/`; then those named in `/etc/devios/modules` and `modules.load=`.
4. linux.

No add-on needs one that comes later. When a file names another in `depends` (install needs update, the USB drivers need usbcore), the loader
brings that one first. A damaged or missing file gives way to the copy that Recovery keeps ([recovery](recovery.md)).

### Who calls whom

Add-ons call each other only through the core's hooks, never by each other's names: acpi.ko's shutdown asks the desktop, the updater and the boot
slots through `deskhook.c` and `updhook.c`. Calls may nest (the updater asks the patcher, which calls the updater's hook to write down the core's
new state), so no hook may hold a lock that the way back needs.

### One new core at a time

A core that does not start gives way to the one before it, and that way back undoes only the last update. So the updater holds the next release
back while a new core waits for its restart, and while a new core that started has not confirmed itself yet (60 seconds after the desktop is up).
The log then says `update: ... is held back` (`core_first()` in `kernel/update.c`). A way back that a power cut interrupted is taken up again at
the next start (`upd_try_left()` in `lib/pkg/pkg.c`). A core that came back keeps its own set of add-ons in `/lib/modules/core-<id>/`.

## Commands

The kernel has no commands of its own. `/usr/bin/<name>` is a small script that starts `/usr/bin/dvsys` (`user/sys/`, package pkg-sys), which
reads text files in `/proc` (`kernel/ptext.h`) and writes to command files. An add-on's own command (gpuinfo, sensors, lights, wifi, lsusb,
nvmeinfo, ...) is a file `/proc/cmd/NAME` that the add-on makes (`kernel/modcmd.h`).

To add a command: its `main` in `user/sys/<area>.c`, a line in `user/sys/cmds.h`, its name in `SYS_CMDS` in `mk/sys.mk`.

## How to make a live patch

For most fixes there is nothing to do: change the code, build, and publish on [your own update feed](update-contract.md). The build tool
(`user/build/dvpatch.c`) compares each function with the running build's, makes `core-patch.dvlp` for the core and one file for each add-on that
is patched, and the updater puts them in.

1. **Write the fix.** New functions, new variables and new texts are fine. A struct, an enum value or a variable that holds running data must keep
   its form: put new data into a new variable.
2. **Say what the build cannot know**, with the macros of `kernel/livepatch.h`:

   | Macro | Use it when |
   |---|---|
   | `DV_NEWVAL(var);` | `var` got a new initial value and the running system is to get it too |
   | `DV_ATPATCH(var) { ... }` | the same, but the running value has to be converted; the code runs while all CPUs stand still |
   | `DV_INUSE_OK(fn, "what changed");` | `fn` is nearly always on some stack, and old and new code may run side by side |
   | `DV_LAYOUT_OK("the printed words");` | a type of running data changed its form, and that is harmless |

   [core-swap](core-swap.md) has the full table.
3. **Read the answer of the build:** `core-patch.txt` and `mod-patch.txt` in the build's output say how many functions changed, or why there is no
   patch. "none it is swapped while it runs" is right for the swapped add-ons.
4. **Try it.** Before the install, `devios-update` (and Software) says "The core changes while the computer runs: no restart", or why not. Afterwards
   `livepatch status -v` lists what is patched. The next start runs the new files with no patches on top.

**Endless loops** stay the old code until a restart. So each is a small frame around a body that can be patched:

| Loop (stays) | Body (can be patched) | File |
|---|---|---|
| `kloop_step` | `kloop_work` | `kernel/task.c` |
| `ap_main` | `ap_round` | `kernel/smp.c` |
| `ux_thread_loop` | `thread_round` | `kernel/uxcore.c` |
| `wd_main` | `wd_round` (the watchdog) | `kernel/debug.c` |
| `xfsd` | `xfsd_round` | `kernel/addons/disk/xfs_cache.c` |

Do the same with a new loop. `ap_round` and `wd_round` are in use at nearly every stop: a change of them needs `DV_INUSE_OK`, and the build says so.

## What needs a restart

- A new `KABI_HASH`: a changed signature of an export in `kernel/kexports.c`, or of a type that one reaches (`kernel/kabi_canon.c` says exactly
  what counts). New exports go into `kernel/kexports_add.c`, which is outside the hash.
- Assembly and the linker script.
- A changed form of running data that cannot be converted at the stop.
- Going back from a patched core to an older one.

Software then offers "Restart to finish" and never restarts by itself. In a virtual machine that restart can be the quick core swap
([core-swap](core-swap.md)).

## Taking another part out of the core

Copy `nethook.c` and `addons/net/net_mod.c` (or `devhook.c` and `addons/disk/swap_mod.c` for a swapped add-on) as a model:

1. A table of functions in a new header, and a hook file in the core with the old names, each passing on to the table or answering harmlessly.
2. The add-on in `kernel/mk/lead-modules.mk` (`LM_MODULES`, `LM_SRC_<name>`, `LM_DEPS_<name>`), and `pkg/mod-<name>.pkg` (`required = 1` when
   the desktop needs it; see [packages](packages.md)).
3. Its place in `load_parts()` in `module.c`, and in `need[]` in `recovery.c` and `kept_mods[]` in `user/recovery/rec_pkg.c` when Recovery needs it.
4. `tools/lkimports.py` stops the build when an add-on uses a name that no export table has.
5. The file must fit the install medium's list (`tools/mkmanifest.py`, 128 entries at most).

## Known limits

- Without acpi.ko nobody asks about unsaved work, and only the core's heat failsafe is left.
- A crash in the code that moves memory pages (swap.ko), in the disk's driver or in XFS stops the system with a saved report.
- An add-on of the boot bundle changes by a patch or at the next start, never by a reload.
- After going back to an older release, its core has no build id in the slot list (`fnv-...` instead).
- When the newest core fails its first start from a switched-off machine, DeviOS comes back with its own add-ons and the programs of the release
  before, until the next release with a new core. `core: running rNNN` in the log is then the installed release's number.
