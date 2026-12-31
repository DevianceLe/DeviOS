# NVIDIA cards

DeviOS can run NVIDIA's own open kernel driver, version 620.85.02, as add-ons, for a few cards of the RTX 4060 and RTX 5060 kind. With it:

- **CUDA programs and `nvidia-smi`** (Linux programs, with NVIDIA's own libraries) use the card, several at once;
- **Vulkan programs** draw with NVIDIA's own Vulkan driver and show windows on the desktop ([vulkan.md](vulkan.md));
- **every monitor on the card** can be lit, each with its own part of the desktop ([multi-monitor.md](multi-monitor.md));
- **the compositor's copies** can go to one of the card's copy engines ([gfxaccel.md](gfxaccel.md));
- `sensors` shows the card's temperatures and fans.

Mesa's NVK (Vulkan, and OpenGL through zink) on these cards is written as nvidia-drm.ko, but not yet tried on a card: [nvidia-drm.md](nvidia-drm.md).

Read this if you have one of the cards below, or want to work on the driver. **None of NVIDIA's files are in DeviOS's repository**: not their source, not
their firmware, not their libraries. You build the add-ons yourself from NVIDIA's published source and take the firmware and libraries from NVIDIA's own Linux
driver of the same version, as described below. This is new and has run on a handful of PCs; expect rough edges.

## The cards

| Card | Chip, PCI id | CUDA | What works |
|---|---|---|---|
| GeForce RTX 5060 Ti (desktop) | GB206 (Blackwell), 10de:2d04 | sm_120 | everything: computing, Vulkan, every monitor, the copy engine (new), the power limit |
| GeForce RTX 5060 Laptop GPU | GB206, 10de:2d59 | sm_120 | computing (CUDA, `nvidia-smi`); a stop and a new start of the card without a restart. The panel only when the laptop gives it to the NVIDIA chip (below), not tried |
| GeForce RTX 4060 (desktop) | AD107 (Ada), 10de:2882 | sm_89 | computing. Monitors: the driver looks at them, but lighting them (stage 2) has not been tried on this chip yet |

They were tried on boards from PNY, ZOTAC and ASUS; the board only changes the limits the card reports. Vulkan has been tried on the RTX 5060 Ti; it
should work the same on the others, since nothing in it depends on the chip. **Any other NVIDIA card** is found and looked at (the
first four steps below only read) and then left alone; the screen stays the firmware's picture, drawn by the CPU. A card is added in
[`nvdv_cards.c`](../kernel/addons/nvidia/nvdv_cards.c), together with what is known to work on it, and its chip family must be one whose firmware tables the
build keeps (GB20x and AD10x today).

All three take the same two firmware files: NVIDIA's own list gives GA10x, AD10x and GB20x `gsp_ga10x.bin` and `ucodes_ga10x.bin`.

## What you need

1. **NVIDIA's open kernel modules, version 620.85.02**, as source. NVIDIA publishes them as `open-gpu-kernel-modules` on GitHub (tag 620.85.02), under the MIT
   licence (and GPL version 2 where they are linked into Linux); the folder has `version.mk`, `src/` and `kernel-open/`.
2. **NVIDIA's firmware for that version**, `gsp_ga10x.bin` and `ucodes_ga10x.bin`. They come with NVIDIA's Linux driver 620.85.02; on a Linux with that driver
   installed they are in `/lib/firmware/nvidia/620.85.02/`. The `nvidia/ad107/` and `nvidia/gb206/` folders of linux-firmware are images for nouveau, a
   different driver, and do not work here.
3. **For CUDA programs and `nvidia-smi`:** NVIDIA's libraries of exactly the same version (`libcuda`, `libnvidia-ml`, `libnvidia-ptxjitcompiler`, and the
   program `nvidia-smi`), from the same driver. They are glibc programs: DeviOS's package `lib-debian` brings Debian's C library for them.
4. **A DeviOS tree that is built** (`make`, [building.md](building.md)), gcc and GNU binutils, Python 3 and make. The add-on for the monitors also needs DeviOS's
   own C++ compiler.

### Building the add-ons

None of this is part of `make` or `build.dv`. Give the source folder each time:

```bash
export NVIDIA_SRC=/path/to/open-gpu-kernel-modules     # version 620.85.02
bash tools/nvidia/build.sh look    # optional: a small nvidia.ko with steps 1 to 4 only, no NVIDIA source needed
bash tools/nvidia/build.sh         # build/nvidia/nvidia.ko: NVIDIA's core and DeviOS's layer
bash tools/nvidia/uvm.sh           # build/nvidia/nvidia-uvm.ko: the memory module CUDA needs (nvidia-uvm.md)
bash tools/nvidia/heads.sh         # build/nvidia/nvidia-heads.ko: every monitor on the card
bash tools/nvidia/gxa.sh           # build/nvidia/nvidia-gxa.ko: the compositor's copies on a copy engine
```

The scripts only read NVIDIA's source: they copy it into a scratch folder of their own, apply DeviOS's patches there and build. Each add-on is made for the
kernel of the tree it was built in (its ABI hash); a kernel with another hash refuses it, so build again after a kernel update. `NVIDIA_OUT=` puts the
results in another folder, `KTREE=` builds for another built tree.

### Putting them on the computer

1. Copy the add-ons to `/usr/share/devios/nvidia/`.
2. **Let the kernel load them.** An installed DeviOS loads an add-on only when a signed list names it with its SHA-256 ([addons.md](addons.md), "Trust"). For
   add-ons of your own that no release carries, that list is `/etc/devios/addons.json` with `addons.json.sig`, signed with your update feed's key
   ([update-contract.md](update-contract.md)), with one entry per file:
   `{"format":1,"build":"NAME","files":[{"path":"/usr/share/devios/nvidia/nvidia.ko","size":N,"sha256":"...","kind":"data"}]}`. It counts from the next
   start ([nvme-root.md](nvme-root.md) says more).
3. Put the two firmware files in a folder, for example `/lib/firmware/nvidia/620.85.02/`.
4. **Write the switch file** `/etc/devios/nvidia.on`. Without it nothing happens at all. It lists the files the driver uses, as `sha256sum` writes them; the
   folder of the line that names `gsp_ga10x.bin` is the firmware folder:

   ```bash
   sha256sum /lib/firmware/nvidia/620.85.02/gsp_ga10x.bin /lib/firmware/nvidia/620.85.02/ucodes_ga10x.bin > /etc/devios/nvidia.on
   chmod 600 /etc/devios/nvidia.on
   ```

   If any file is missing or differs from its sum, nothing is loaded. A line `power W` or `power max` sets the power limit at every start (below).
5. Restart. The start job `/usr/share/devios/boot-jobs.d/nvidia` loads `nvidia.ko`, takes the card through steps 5 to 11, loads `nvidia-uvm.ko`, then the
   monitors' add-on and the copy engine's, and only then lets the desktop start, so the desktop finds every monitor at once.

`dmesg | grep nvidia` shows how far it got. A start that ends with `[11 ready]` has `/dev/nvidia0`.

**The start mark.** Before it touches the card, the start job writes `/var/lib/devios/nvidia.start`, and removes it once the computer has run three minutes with
the card or is switched off in order. If the mark is still there at a start, the start before did not last, and the card is left alone (the log says
`THE CARD IS LEFT ALONE`). Delete the mark to let the next start try again.

### Programs: CUDA and nvidia-smi

Put NVIDIA's libraries and `nvidia-smi` in a folder of their own (for example `/opt/nvidia/`), and tell the kernel to start the programs there with Debian's
loader: a line in `/etc/devios/loaders` of the form `FOLDER/ LOADER`, such as
`/opt/nvidia/ /usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2`. Then run them with `LD_LIBRARY_PATH` naming the folder of NVIDIA's libraries.

- The driver does not care which kernels a program brings: a program for the RTX 4060 needs code for sm_89 (or PTX that the driver compiles), one for the
  RTX 5060 cards sm_120.
- NVIDIA's libraries of 620.85.02 use no AVX at all, and Debian's C library picks AVX2 code only where the processor has it, so they run on processors without
  AVX2. A program you built on a Linux whose start files mark it as needing x86-64-v3 is refused by Debian's loader on such a processor
  (`CPU ISA level is lower than required`): after checking with `objdump` that it really has no AVX, `objcopy --remove-section .note.gnu.property` removes the
  mark.
- To NVIDIA's core every program is an ordinary user, never an administrator, so `nvidia-smi -pl` is refused: the power limit goes through the driver itself.

## The start, step by step

| Step | What happens |
|---|---|
| 1 found | the card, and which row of the card table it is |
| 2 BARs | its memory windows, and which graphics chip shows the firmware's picture |
| 3 types | how the windows are cached; whether the firmware left an IOMMU translating |
| 4 chip | the chip's own registers, only when the card is awake |
| 5 firmware | only a card of the table, with no IOMMU on, and both firmware files there |
| 6 layer | DeviOS's layer tests itself |
| 7 core | NVIDIA's core is awake: `/dev/nvidiactl` |
| 8 card | **the first write to the card** (for a card with a fragile link, its root port's error mask first) |
| 9 irq | its interrupt |
| 10 start | the card's own processor (GSP) starts its firmware |
| 11 ready | `/dev/nvidia0`; the log names the video BIOS version the core read |

Loaded by hand (`modload /usr/share/devios/nvidia/nvidia.ko`), the add-on goes to step 4 and changes nothing. The start job then asks for the rest. Each step
logs `[N name] ...`, so the last number tells where a start ended.

| Setting | Meaning |
|---|---|
| `nvidia.steps=N` | go up to step N |
| `nvidia.fw=FOLDER` | where the firmware is (default `/lib/firmware/nvidia/620.85.02`) |
| `nvidia.limit=S` | how long a step or a call into the core may take; 90 s |
| `nvidia.reg="Name=1;..."` | settings of NVIDIA's core, in NVIDIA's own names |
| `nvidia.msg=RULE` | what the core logs, in NVIDIA's own syntax: `@2` notices and up (the default), `off`, `:` everything; before step 7 |

They go on the kernel's command line, or as lines like `steps 7` in `/etc/devios/nvidia.conf`, or while the add-on runs into its control file:
`echo "steps 7" > /proc/driver/nvidia/devios` (also `fw FOLDER`, `limit S`, `stop`, `test layer`, `test core`, `power W`). Reading that file shows the step,
counters, and what the driver holds.

## The power limit

On the desktop RTX 5060 Ti, `echo "power 170" > /proc/driver/nvidia/devios` (at step 11) sets the card's power limit to 170 W, as `nvidia-smi -pl 170` would;
`power max` sets the card's usual limit. A line `power 170` in `nvidia.on` does it at every start. **Only stock limits:** nothing above the card's usual
limit (180 W on the RTX 5060 Ti) is set. The log says `nvidia: power limit 170 W (was 180)`, or in one sentence why nothing was set.

NVIDIA's open source passes the two requests involved to the card's firmware without describing them; their layout was recorded from `nvidia-smi` 620.85.02 on
that card. So the limit is offered only for that card and that version, and nothing is set when an answer looks different. The RTX 4060 and the laptop chip
are refused with a line in the log (a laptop's firmware runs its own power budget).

## Temperatures and fans

`sensors` shows the chip's and its memory's temperature and each fan that has turned since the card started, read from a page of figures that NVIDIA's core
shares and the card's firmware updates every 250 ms (the way `nvidia-smi` reads them). Nothing there sets anything. Desktop cards stop their fans while
cool, which shows as one line `stopped`; a laptop's chip has no fans of its own ([fans.md](fans.md)).

## Laptops with two graphics chips

On a laptop whose panel hangs on the processor's graphics (the laptop's switch in "hybrid"), step 2 says so (`the screen is shown by ... this card only
computes`), the driver tells NVIDIA's core there is no picture, and neither the monitors' add-on nor the copy engine take anything by themselves. A monitor
on the laptop's HDMI port is lit only with `/etc/devios/nvidia-heads.on` ([multi-monitor.md](multi-monitor.md)). To have the panel on the NVIDIA chip, switch the
laptop's firmware to its "discrete only" mode; the processor's graphics are then off. Neither way has been tried. The processor's own graphics have only a
first look so far ([amdigpu.md](amdigpu.md)).

The firmware leaves such a second chip's memory windows switched off; step 4 then does not read them, and step 8 switches them on.

## Laptops: the firmware's power budget (`nvdv_acpi.c`)

NVIDIA's core asks the machine whether it is a notebook, whether it runs on mains, and the firmware's `_DSM` methods for the card: there a
laptop keeps its own power budget (NVPCF on `\_SB.NPCF`: the configurable TGP and Dynamic Boost; GPS; NBCI; JT's capabilities). The layer
answers these as NVIDIA's Linux layer does (`nv-acpi.c`, `nv.c`); the firmware's AML runs in acpi.ko's interpreter (`aml.c`, compiled in) on
hwfacts.ko's copies of the DSDT and SSDTs:
- notebook: SMBIOS chassis 9 or 10, or with no SMBIOS the FADT's profile "Mobile"; battery: a `_BIX`/`_BIF` that says rechargeable; power
  source: `_PSR` of the AC adapter (ACPI0003); `_DSM` on the card's node (found by its PCI address) or `\_SB.NPCF._DSM`; the d3cold `_DSM`
  on the node above it.
- **Nothing is written:** a write of the firmware's code to memory, a port or PCI configuration stops that evaluation (the driver gets
  "failed"); no EmbeddedControl space. And refused by name: JT/NVHG/GPS power control, Optimus's power state (NVOP 0x1A/0x1B), GPS's CPU
  limits and power modes, NVPCF 2.x function 9 (the CPU's power limit). Every `_DSM` function that would switch the card's power is
  refused, so a started card stays in D0 (a few watts more at idle than Linux with RTD3).
- No ACPI events reach DeviOS yet (no SCI), so a change of the power source or an NVPCF notification is seen only when the driver asks again.
- **The D-notifier.** A notebook's firmware sets the card's level with `Notify(card, 0xD1..0xD5)` (Linux: `rm_acpi_notify`), and the
  driver answers with GPS 0x13. Without ACPI events the card would never get one, so at the start the layer gives D1 on a notebook on
  mains whose GPS lists 0x13, as the firmware's first Notify would (`ACPI: D-notifier D1 given at the start ...`; `nvidia.dnotify=0`:
  not). `echo "dnotify N" > /proc/driver/nvidia/devios` (1 to 5, at step 11, notebooks only) gives Dn by hand; the file's `dnotify`
  line says what was given.
- **The configurable TGP.** NVIDIA's core applies a laptop's configurable TGP by itself only when the firmware offers it in GPS
  (PSHARESTATUS 0x20 bit 20, then PSHAREPARAMS 0x2A with the offset at byte 36), and then sends it to the card's firmware once. Some
  laptops keep the number in NVPCF but never offer it in GPS. So the layer asks NVPCF function 2 once, on a notebook on mains, reads the
  offset (signed, 1/8 W; 0 or above 100 W is not believed) and adds the offer to the firmware's GPS answers; every other answer stays
  the firmware's. It is the firmware's own number: no clock is touched, nothing above what the firmware gives. Dynamic Boost (power moved
  from the processor's budget) needs NVIDIA's `nvidia-powerd` and is not given. Only at the start. The log says
  `ACPI: configurable TGP +N W given to the card at the start` or why none was offered; `nvidia.ctgp=0`: not offered.
- Desktops (SMBIOS chassis desktop/tower..., or the FADT's Desktop/Workstation/server): no namespace at all; not a notebook, no battery,
  on mains, every `_DSM` "not supported".
- The log: `nvidia: ACPI: a notebook (...), battery yes; the card ... (_DSM), power source ..., NVPCF ...` once, then one line per `_DSM`
  function the first time. `nvidia.acpi=0` (command line or `/etc/devios/nvidia.conf`) answers "not supported" to all of it, as before.

**How far it got:** on two RTX 5060 Laptop GPUs (Max-Q, 50 W) both D1 and the configurable TGP (+50 W) were given at the start, but
the cards still run at about 1,920 MHz and 26 W under load and nvidia-smi still shows a 50 W limit: something else caps them. Open.

## How it works

`nvidia.ko` is NVIDIA's core (`nv-kernel.o`, built from their source with gcc and NVIDIA's own Makefile) linked with DeviOS's layer below it. The layer gives
the core what it asks of any operating system (memory, locks, timers, PCI, its registry, firmware files) and gives programs the device files that NVIDIA's
libraries use. The core is portable and needs no change of DeviOS's kernel.

| File in `kernel/addons/nvidia/` | What is in it |
|---|---|
| [`nvdv.h`](../kernel/addons/nvidia/nvdv.h), [`nvdv_core.h`](../kernel/addons/nvidia/nvdv_core.h) | the layer's state and its rules |
| [`nvdv_mod.c`](../kernel/addons/nvidia/nvdv_mod.c) | the add-on, its settings and steps, `/proc/driver/nvidia/devios` |
| [`nvdv_look.c`](../kernel/addons/nvidia/nvdv_look.c) | steps 1 to 4: what the computer and the card say; nothing is written |
| [`nvdv_start.c`](../kernel/addons/nvidia/nvdv_start.c) | steps 5 to 11, and the stop |
| [`nvdv_cards.c`](../kernel/addons/nvidia/nvdv_cards.c), [`nvdv_cards.h`](../kernel/addons/nvidia/nvdv_cards.h) | the cards DeviOS knows and the rules that depend on the card |
| [`nvdv_os.c`](../kernel/addons/nvidia/nvdv_os.c) | what NVIDIA's core asks of any system: memory, text, time, PCI, settings, firmware |
| [`nvdv_ctx.c`](../kernel/addons/nvidia/nvdv_ctx.c) | every call into the core: guard, limit, waits, tasks, timers |
| [`nvdv_mem.c`](../kernel/addons/nvidia/nvdv_mem.c), [`nvdv_pages.c`](../kernel/addons/nvidia/nvdv_pages.c) | pages for the card and for programs, mappings, windows |
| [`nvdv_dev.c`](../kernel/addons/nvidia/nvdv_dev.c) | `/dev/nvidiactl` (195:255), `/dev/nvidia0` (195:0), `/proc/driver/nvidia` |
| [`nvdv_names.c`](../kernel/addons/nvidia/nvdv_names.c) | files in `/proc` and `/sys` that NVIDIA's libraries read before they use the card |
| [`nvdv_link.c`](../kernel/addons/nvidia/nvdv_link.c) | what the core's NVLink library asks for, also on a card without NVLink |
| [`nvdv_uvm.c`](../kernel/addons/nvidia/nvdv_uvm.c) | the core's side of UVM ([nvidia-uvm.md](nvidia-uvm.md)) |
| [`nvdv_kapi.c`](../kernel/addons/nvidia/nvdv_kapi.c) | NVIDIA's kernel interface to its core, exported for the other add-ons |
| [`nvdv_power.c`](../kernel/addons/nvidia/nvdv_power.c), [`nvdv_heat.c`](../kernel/addons/nvidia/nvdv_heat.c) | the power limit; temperatures and fans |
| [`nvdv_test.c`](../kernel/addons/nvidia/nvdv_test.c), [`nvdv_fake.c`](../kernel/addons/nvidia/nvdv_fake.c) | the layer's tests (`test NAME` into the control file), no card needed |
| [`nvheads.c`](../kernel/addons/nvidia/nvheads.c), [`nvheads_con.c`](../kernel/addons/nvidia/nvheads_con.c), [`nvkms_os.c`](../kernel/addons/nvidia/nvkms_os.c) | `nvidia-heads.ko`: NVIDIA's nvidia-modeset with DeviOS's layer and client ([multi-monitor.md](multi-monitor.md)) |
| [`nvgxa.c`](../kernel/addons/nvidia/nvgxa.c), [`nvgxa_eng.c`](../kernel/addons/nvidia/nvgxa_eng.c) | `nvidia-gxa.ko`, the copy engine ([gfxaccel.md](gfxaccel.md)) |
| [`nvdesk.c`](../kernel/addons/nvidia/nvdesk.c) | an older display add-on for the GB206 that keeps the firmware's mode and flips between two pictures; off unless its own switch file exists (see the file's top) |
| [`uvm/`](../kernel/addons/nvidia/uvm) | the small Linux under NVIDIA's UVM ([nvidia-uvm.md](nvidia-uvm.md)) |

| File in `tools/nvidia/` | What it does |
|---|---|
| [`build.sh`](../tools/nvidia/build.sh) | copies NVIDIA's source, applies the patches, keeps only the needed chips' tables, builds the core, then the layer, then stubs for what is never needed |
| [`ourchips.py`](../tools/nvidia/ourchips.py) | keeps only the firmware tables of the GB20x and AD10x chips in the core (about 0.17 MB of them) |
| [`breathe.patch`](../tools/nvidia/breathe.patch) | every wait inside NVIDIA's core gives the CPU away |
| [`nosnoop.patch`](../tools/nvidia/nosnoop.patch) | the core treats the chipset as unable to use PCIe No Snoop (below) |
| [`stubs.py`](../tools/nvidia/stubs.py) | functions the core links against that this use never needs: they answer "not supported" with one log line each |
| [`uvm.sh`](../tools/nvidia/uvm.sh), [`heads.sh`](../tools/nvidia/heads.sh), [`gxa.sh`](../tools/nvidia/gxa.sh), [`desk.sh`](../tools/nvidia/desk.sh) | the other add-ons |
| [`cxxwrap.sh`](../tools/nvidia/cxxwrap.sh) | DeviOS's C++ compiler as the compiler for nvidia-modeset's DisplayPort library |

**Calls into the core.** Every way into NVIDIA's core goes through one guard with a time limit. Every wait inside the core gives the CPU away after 2 ms; with
a spinlock held it cannot, and gives up after 5 seconds, before the kernel's watchdog. A crash or a call past its limit ends that call with an error and puts
the driver *down* for good: the card may no longer write to memory, and what the core held is not freed. From step 8 on `/tmp/nvidia.stopped` marks a start
that did not end well; nothing starts the card again before a restart, because a card whose firmware has started may need one.

**Interrupts during the start.** DeviOS's kernel runs with interrupts closed and opens them when it has nothing to do. The core waits for the card's first
interrupt inside step 10, so its waits open them for a moment on CPU 0 (never with a spinlock held).

**Memory the card can write to.** Every frame of memory given to the core is counted; only what is counted as the driver's goes back. When a start fails, the
core gives its memory back, but the card's processor may still write there: so from the start of the card's firmware on, freed pages are only noted, and go
back when the start was good or the card is quiet after a stop. After a failure, bus mastering is closed and the pages stay the driver's. Scattered pages
that the core wants as one piece get a window of addresses in a slot of the kernel's page table that belongs to the driver; addresses are never used twice
before a restart.

**Windows above 512 GiB.** Some laptops' firmware puts the card's memory windows at 8 TiB. The kernel maps device memory only below 512 GiB, so the layer
maps such a window in the kernel's own top table at its physical address, in 2 MiB pages, uncached. Programs map the card's memory through their own tables,
write-combining.

**Caches and No Snoop.** The kernel's own mappings of system memory are always cached, also for memory the core asks for as uncached. So every request of the
card must be snooped. NVIDIA's core switches PCIe No Snoop on in the card's device control register; an AMD root complex honours that, writes the card's data
past the caches, and the CPU reads its own stale line (the start then fails in the core's copy-engine self-test). `nosnoop.patch` makes the core leave No
Snoop off, and step 8 and step 10 clear the bit and say so, since the firmware may have set it.

**An IOMMU.** The layer hands the card the computer's own physical addresses, so a remapping unit that the firmware left translating would stop the card's
firmware from starting. Step 3 reads the ACPI tables (DMAR for Intel VT-d, IVRS for AMD-Vi) and each unit's status register; if one translates, or a VT-d
protected memory region is on ("DMA protection before the start" in some setups), step 5 stops before anything is written. VT-d being enabled in the setup
is fine by itself; switch the DMA protection off, or the IOMMU as a whole. DeviOS does not switch a unit off itself.

**Power states.** DeviOS never sends the card to sleep: NVIDIA's dynamic power management is off, and the laptop's ACPI methods for the card answer "not
supported". A started card stays in D0 (a few watts more at idle than Linux with runtime power management). Step 4 stops at a card that is asleep already
(`the card is in power state D3`); a card that the firmware switched off completely is not on the bus at all.

**A fragile link.** On some laptops a harmless PCIe error at the card's root port has, under Linux, set off an error recovery that failed and cut the card off.
DeviOS has no such recovery at all. For these cards the driver also masks the same two errors (Unsupported Request, ACS violation) at the root port above the
card, refuses every write of the core that would reset the card or retrain or switch off its link, and never reads the card's windows while it sleeps.

**Who asks.** The core frees a program's objects when its file is closed and checks the owner; a file can be closed after its program has ended, so each file
remembers who opened it. Writes to other devices' configuration are refused for every card, and so are writes that would move, resize or close one of the
card's windows.

**The firmware's picture** lies at the start of the card's BAR1. The layer tells the core where it is, and the core keeps that memory and maps it at the same
place when it turns BAR1 from direct to translated; it treats the picture as somebody else's and neither saves nor switches the display. The desktop goes on
in that picture while the card starts.

**Names in `/proc` and `/sys`** that NVIDIA's libraries read before they use the card and DeviOS does not have otherwise (`/proc/devices`,
`/proc/sys/vm/mmap_min_addr`, `/sys/module/nvidia/initstate`, the size of memory blocks, node 0's CPUs, the card's `numa_node`) come with the add-on and hold
true values only.

## When something goes wrong

- `dmesg | grep -E 'nvidia|NVRM'`: the last `[N name]` line tells the step, and its text why.
- `modunload nvidia` answers "busy" while the card runs or a program has a device open: `echo stop > /proc/driver/nvidia/devios` first.
- `the firmware left an IOMMU on`: see above.
- After a failed start, restart the computer before trying again (`/tmp/nvidia.stopped`), and remove `/var/lib/devios/nvidia.start` if the start job left
  the card alone.
- `Slow RPC response from GPU0 GSP` warnings come from NVIDIA's core when the card's firmware answers a request after more than 66 ms. A few requests do that
  regularly (a clock boost that CUDA asks for after a pause, UVM's start); it is the firmware's own work. `yield_back` in the control file shows how long the
  CPU was away when the core gave it up; it should stay a few hundred microseconds.
- Kernel log lines `non-privileged context tried to allocate privileged object (class 0xc2)` come with every Vulkan start; NVIDIA's core writes them for a
  normal user client, also on Linux.

## Limits

- **No ready package.** You build the add-ons and fetch NVIDIA's files yourself, and do it again for another driver version or a kernel with another ABI.
  Everything is for 620.85.02 only.
- **Vulkan only, glibc programs only.** No OpenGL or EGL through NVIDIA's driver, and musl programs (Alpine's) cannot load NVIDIA's libraries
  ([vulkan.md](vulkan.md)). Mesa's NVK for musl programs: [nvidia-drm.md](nvidia-drm.md), not yet tried on a card.
- **The picture at the start.** The desktop's size is the one the firmware's picture had at the start: DeviOS's UEFI loader takes the largest 32-bit mode up to
  1920x1080 that the firmware offers. If no monitor answered the card's firmware at power-on, that may be only 800x600, and it stays so until the next start
  (`\EFI\DeviOS\start.log` on the EFI partition lists the modes: `picture: N modes ...`). Lighting the monitors in their own modes is the monitors' add-on's
  work ([multi-monitor.md](multi-monitor.md)).
- No managed CUDA memory (`cudaMallocManaged`, [nvidia-uvm.md](nvidia-uvm.md)), no sleep states, no PCIe error recovery, no restart of the card without a
  restart of the computer after a failure.
- Only the cards in the table.
