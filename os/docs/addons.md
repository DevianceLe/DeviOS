# Add-ons: the kernel's loadable parts

Drivers and most other parts of the kernel are add-ons: files that the core loads at the start, and that can be unloaded, loaded or **replaced
while the system runs**. A driver that is replaced takes the running hardware over from the old one, so music keeps playing and downloads keep
going; the pause is a few milliseconds. A driver that crashes is unloaded and started again instead of taking the system down.

This file is for people who write or debug an add-on. Which parts of the kernel are add-ons, and their hooks into the core, are in
[small-core](small-core.md); live patches of add-ons are in [core-swap](core-swap.md).

## Commands

```
modlist [-m]                  the loaded add-ons, their devices and users; -m: memory figures too (for leak checks)
cat /proc/modules             the same in Linux's columns
cat /proc/modset              which core runs, its ABI, and the folder its add-ons come from
modload NAME | FILE.ko        load one (its dependencies first); it binds the devices it drives that no other add-on has
modunload NAME                refused while another add-on uses it or a task is inside it
modreload [-c] NAME [FILE.ko] replace it with the file on disk (or FILE.ko), keeping the running hardware; -c: cold, the device is reset
modinfo NAME | FILE.ko        name, version, ABI, dependencies, the devices it drives
```

On the kernel command line (`/etc/devios/cmdline`, one line):

| Option | Effect |
|---|---|
| `modules=off` | load no add-on from the drive. The core still starts to the rescue screen |
| `modules.blacklist=a,b` | leave these out |
| `modules.load=a,b` | always load these |
| `module.unsigned=1` | skip the signature check. For tests only |

`/etc/devios/modules` lists add-ons to load always, one name per line.

## Where they are

| What | Where |
|---|---|
| Installed add-ons | `/lib/modules/<KABI_HASH>/<name>.ko` |
| Which core they belong to | `/lib/modules/<KABI_HASH>/core.id` |
| A set kept for the core that runs now, while a new core waits for its restart | `/lib/modules/core-<id>/` |
| Add-ons a start needs before the drive can be read | inside `kernel.bin` (the boot bundle, [small-core](small-core.md)) |
| The source | `kernel/addons/<group>/`, one main C file per add-on that includes the others |
| The build rules | `kernel/mk/lead-modules.mk`: `LM_MODULES`, `LM_SRC_<name>`, `LM_DEPS_<name>`; `make modules` writes `kernel/mod/*.ko` and `kernel/mod/outputs.txt` |
| The packages | `pkg/mod-<name>.pkg` ([packages](packages.md)) |

`kernel/mod/outputs.txt` lists `<file in the tree> <path on the disk>` for each add-on. DeviOS's own build (`build.dv`, step `modules`) takes
the same lists, so `make` and a build inside DeviOS give the same files.

## The add-ons

Besides the parts that left the core (acpi, swap, sound, hwfacts, net, desktop, livepatch, update, linux, install: see
[small-core](small-core.md)), these are built from `kernel/mk/lead-modules.mk`:

| Group | Add-ons |
|---|---|
| Network cards | `e1000`, `i219`, `aqc113` (Aquantia 10 Gbit/s), `rtl81xx` (Realtek RTL8101 to 8169), `rtl8127` (Realtek RTL8127A, 10 Gbit/s), `r8152` (USB), `cdc-ncm` (USB adapters, [usb-net](usb-net.md)) |
| Wi-Fi | `ath10k` (Qualcomm QCA9377), `rtw89` (Realtek RTL8851BE) |
| Sound | `snd-hda` (HD Audio), `snd-usb-audio` (USB headsets and speakers) |
| Graphics | `amdgpu` (Radeon Vega, [radeon-driver](radeon-driver.md)), `radeonhd` ([radeonhd](radeonhd.md)), `amdigpu` ([amdigpu](amdigpu.md)), `intelgfx` ([intel-driver](intel-driver.md)) |
| USB | `usbcore` (xHCI and the USB core), `usb-hid`, `usb-storage`, `uvcvideo` (webcams), `btusb` ([bluetooth](bluetooth.md)) |
| Drives and file systems | `nvme` ([nvme](nvme.md)), `vfat`, `ntfs`, `smbfs` ([netmount](netmount.md)); `xfs`, `ext4`, `ata`, `ahci`, `mediafs` in the boot bundle |
| Touchpads on I2C | `i2c-dw`, `gpio-amd`, `i2c-hid` ([i2c-touchpad](i2c-touchpad.md)) |
| Power and heat | `sensors` ([fans](fans.md)), `powerplan` |
| Virtual machines | `kvm` ([kvm](kvm.md)) |
| Boot | `panic`, `ps2`, `rescue`, `intro` (boot bundle) |

The NVIDIA add-on comes in its own package ([nvidia](nvidia.md)).

## Writing an add-on

An add-on is one C file compiled with the kernel's flags plus `-DMODULE` into an ELF64 relocatable object. The core loads it below 2 GiB (the
small code model), links its undefined names against the core's export tables and other add-ons' `MOD_EXPORT`s, and calls its entry points.
`kernel/module.h` is the contract; read it first.

```c
#include "module.h"
static int  my_init(struct module *self);
static int  my_probe(struct module *self, const struct pci_dev *d);
static void my_remove(struct module *self, const struct pci_dev *d, int handover);
MOD_INFO_BEGIN("e1000", "1.0", "Intel 8254x Ethernet")
    .npci = 1, .pci = { { 0x8086, 0x100E, MOD_ANY_CLASS, MOD_ANY_CLASS } },
    .init = my_init, .probe = my_probe, .remove = my_remove,
MOD_INFO_END
```

| Entry point | When |
|---|---|
| `init(self)` | once, after linking. 0, or `-errno` and the load fails |
| `load_state(self, buf, len, version)` | on a reload: what the previous instance's `save_state` wrote. 0 takes it over, with the previous instance's resources |
| `probe(self, dev)` | for each PCI device that matches the id table and has no driver yet. 0 means bound |
| `remove(self, dev, handover)` | unbind. Stop the device's DMA, unless `handover` is set: then leave the hardware running for the next instance |
| `save_state(self, buf, cap)` | before a reload: write at most `cap` bytes (64 KiB), return the length, or < 0 to reload cold |
| `exit(self, handover)` | the last call before the memory goes |
| `hooks` | more entry points by name, `{ "name", fn }`, ended by `{ 0, 0 }`; the core finds them with `mod_hook(m, "name")` |

Rules:

- **Resources belong to the instance.** `mod_dma_alloc` memory, pollers (`mod_poller_add`) and tasks (`mod_task_spawn`) are freed when it
  unloads, and handed to the next instance when its `load_state` returns 0. An add-on with a task still running cannot be unloaded.
- **Who keeps a pointer allocates the object.** The core's `netp_if` and sound state are the core's; a driver's `netp_drv` or `sound_drv` is the
  driver's, and the driver drops it with `netp_detach` or `sound_detach` before it goes.
- **`mod_call` returns `rax`.** Cast the result to the function's own type: an `int` function leaves the upper half undefined.
- **USB drivers** list their ids in `.usb` (`.nusb`); the loader brings them when such a device is plugged in.
- **Flags** (`mod_info.flags`): `MOD_F_RELOAD_IDLE` (its users hold state it cannot hand over: a reload waits until they are gone),
  `MOD_F_LIVE` (a swapped add-on, `kernel/modlive.h`), `MOD_F_CASCADE` (a provider like usbcore: a reload first unloads the add-ons that use it,
  `kernel/drvmod.h`), `MOD_F_STAYS` (boot bundle, `kernel/bootmods.h`).
- **Every name you use must be exported.** `tools/lkimports.py` checks the add-ons in `LM_CHECKED` at build time; for the others a missing name
  shows only when the file is loaded.
- Commands of an add-on are files in `/proc/cmd/` (`kernel/modcmd.h`); the user side is `user/sys/addon.c`.

## The interface and its hash

`kernel/kexports.c` is the table of what add-ons may call. Its names, the declarations they reach and the non-function declarations of
`kernel/module.h` are the module ABI. `tools/kabi.py` (with `tools/kabi_host.c`) on a PC, and dvmake's `kabi` step in DeviOS, hash them into
`KABI_HASH` in `kernel/kabi.h`; `kernel/kabi_canon.c` is the one implementation both use and says exactly what counts. New functions,
macros and comments leave the hash alone; a changed signature or a changed type that an export reaches makes a new one. Every add-on carries
the hash it was built with, and one with another hash is refused.

**New exports go into `kernel/kexports_add.c`**, which is outside the hash, so a live patch can add them. An add-on that uses one loads in every
core that has it; a core without it refuses the add-on and says which name is missing. Entries there are never removed or changed until the next
base ABI. `kernel/kexports_add.h` has the rules; `kernel/kexports_ux.c` holds what linux.ko needs of the core.

**Each core loads the add-ons built for it.** Two cores with the same hash may still differ, so the core takes a fingerprint of its own code
(`/proc/modset` shows it). When an update brings a new core, the updater first copies the running core's set to `/lib/modules/core-<id>/` and
writes `next` into `core.id`; the running core keeps loading from its copy, and the new core takes the installed files at its first start. When a
new core's try confirms itself, the kept sets go ([core-slots](core-slots.md)).

## Trust

On an installed drive an add-on loads only when its SHA-256 is in the installed build's signed list of files (`upd_module_trusted`;
`kernel/modtrust.c` has the signature check, built from `kernel/update.c`). A kept set is checked against its own signed list. Add-ons on boot
media came with the kernel, and those of the boot bundle are part of the core's image. Your own builds of add-ons can be allowed one by one
on a second list ([self-kit](self-kit.md)). Without your own update key nothing new is trusted ([update-contract](update-contract.md)).

## How a reload works

1. The new file is read and checked first: its magic, ABI hash, sections, trust, and every name it imports. If anything is wrong, the running
   driver is not touched: `module: FAILED <file>: <why>`.
2. The old instance saves its state (ring positions, codec setup, stream addresses) and detaches from the core **without stopping the
   hardware**; its DMA memory is handed on.
3. The new instance loads the state, checks that the hardware still runs as described (HD Audio: the RUN bit and the buffer list's address;
   network cards: receive and transmit on, the ring's address), and carries on at the same descriptors. The network interface and the mixer
   belong to the core and never notice: `net: eth0 attached to e1000 again (link held)`, `sound: snd-hda attached warm`.
4. If the new one fails (in init or probe, binds fewer devices, or crashes within 60 seconds), the previous version's bytes, which are kept in
   memory, are loaded again with the saved state: `module: FAILED <name>: <why>; back to the previous version`.

A cold reload (`modreload -c`) passes no state: the new instance resets the device as at the start. A cold restart of a sound stream loses the
few milliseconds the device had fetched but not played; a warm reload loses nothing.

## Crashes

The core calls into an add-on only through `mod_call`. A CPU fault inside such a call, in the add-on or in core code it called, makes `mod_call`
return `-EFAULT` instead of a panic. That works in every task, on any CPU, and in the main loop on CPU 0. Then:

- the add-on is marked dead, its devices lose bus mastering (so no DMA lands in freed memory), and it is unloaded;
- it starts again cold after one second, at most 3 times in 10 minutes. A fourth crash leaves it unloaded, with the desktop notice
  "Driver stopped";
- a swapped add-on starts again with its data instead ([small-core](small-core.md)).

A fault in the driver of the drive the root lives on cannot be survived: that is a panic with a saved report.

## The log

```
module: load <name> <version> abi <hash> at <addr> size <n>
module: unload <name>
module: reload <name> <old> -> <new> state adopted|cold pause <ms> ms
module: <name> crashed: <fault> at <symbol>
module: <name> restarted after a crash (<n> of 3)
module: FAILED <name>: <reason>
module: autoload <n> modules for <m> devices (<k> files) in <ms> ms
```

## Limits

- One load, unload or reload at a time.
- The ABI hash does not see a constant's value that add-ons pass to an export when no exported declaration mentions it (a flag bit). Put such
  constants in `kernel/module.h`, or raise `KABI_EPOCH` in `kernel/kexports.c` when you change one.
- An add-on of the boot bundle is never reloaded; it changes by a live patch or at the next start.
