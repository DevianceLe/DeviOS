# Radeon Vega 8 graphics: the display and the copy engine

The add-on `amdgpu` drives the graphics of AMD's Raven Ridge and Picasso processors (Ryzen 2000 and 3000 with Radeon Vega graphics, PCI ids 1002:15dd and
1002:15d8): the display engine (DCN 1.0), the copy engine (SDMA 4.1), the security processor that loads its firmware (PSP 10), and the panel's backlight. It
has run on one laptop with a Ryzen 5 2500U. This document is about the picture on the screen; the 3D engine and the interface Mesa uses are in
[radeon-3d.md](radeon-3d.md), OpenGL programs in [opengl.md](opengl.md).

**What you get:** no tearing (page flips at vblank, with three buffers so that the desktop never waits for a refresh), the pointer on a hardware cursor plane,
a Brightness slider in Settings > Appearance, the copy engine moving each frame into the screen and doing the compositor's copies
([gfxaccel.md](gfxaccel.md)), and the chip's temperature for `sensors`. **What you don't get:** another resolution than the firmware's, a second monitor.

## Using it

The kernel loads the add-on by itself for those two PCI ids; it comes in the package `mod-amdgpu`, its firmware in `firmware-amdgpu`. QEMU has no such chip,
so there the add-on is not loaded and the desktop draws into the firmware's picture as on any PC.

`gpuinfo` prints what the driver found (its `gpu:` lines of this start) and the live registers; `cat /proc/amdgpu` shows the same. Each stage that writes to
the chip says so in the log before it starts (`gpu: <stage>: starting`), and each failure says `gpu: <stage> failed: <why>` and leaves the screen on the
firmware's picture.

### Switches

In `/etc/devios/cmdline` or on the kernel's command line. They count from the next start, or after `modreload -c amdgpu`.

| Switch | Default | What it does |
|---|---|---|
| `gpu=off` | | no driver at all: the firmware's picture, as without the add-on |
| `gpu.aux=0` | on | do not read the panel's EDID and DisplayPort data over AUX |
| `gpu.flip=0` | on | no page flips and no cursor plane |
| `gpu.cursor=1` | off | the cursor plane alone, without flips |
| `gpu.compose=0` | on | two flip buffers instead of three: each frame waits for the flip before it |
| `gpu.bl=0` | on | leave the backlight alone (no Brightness slider) |
| `gpu.sdma=0` | on | no copy engine (and no 3D) |
| `gpu.sdmapresent=0` | on | the engine runs, but the CPU copies the frames |
| `gpu.accel=0` | on | no engine for the compositor's copies |
| `gpu.psp=0` | on | write the SDMA firmware directly instead of through the PSP |
| `gpu.fail=STAGE` | | fail on purpose, to see the way back: `mmio`, `vbios`, `aux`, `bl`, `cursor`, `flip`, `compose`, `sdma`, `present`, `accel`, `gfx` |
| `gpu.fakeflip=1` | | QEMU only, with `modules.load=amdgpu`: the flip path with two RAM buffers instead of a chip |

## How it works

The add-on is one C unit ([`amdgpu.c`](../kernel/addons/gpu/amdgpu.c)) that includes the driver's files:

| File in `kernel/addons/gpu/` | What is in it |
|---|---|
| [`gpu.c`](../kernel/addons/gpu/gpu.c) | finding the chip, its registers (BAR5), the stages and their switches, `gpuinfo`, the self-test `gpu`, the brightness keys, the temperature |
| [`gpu_atom.c`](../kernel/addons/gpu/gpu_atom.c) | the video BIOS (the copy at 0xC0000) and its ATOM tables; EDID parsing |
| [`gpu_dcn.c`](../kernel/addons/gpu/gpu_dcn.c) | DCN 1.0: what the firmware left on, DisplayPort AUX, page flips, the cursor plane, the backlight's PWM |
| [`gpu_eng.c`](../kernel/addons/gpu/gpu_eng.c) | the PSP and its firmware loading, the SMU, the GART, the SDMA ring, the frame copies, the engine's self-test |
| [`gpu_regs.h`](../kernel/addons/gpu/gpu_regs.h) | register numbers, made from AMD's MIT-licensed headers |
| [`gfxaccel.c`](../kernel/addons/gpu/gfxaccel.c) | `/dev/gfxaccel`, with the SDMA as its engine |
| [`gpu_gfx.c`](../kernel/addons/gpu/gpu_gfx.c), [`gpu_vm.c`](../kernel/addons/gpu/gpu_vm.c), [`gpu_drm.c`](../kernel/addons/gpu/gpu_drm.c), `gpu_gl.c`, `gpu_hang.c`, `gpu_fake.c` | 3D: [radeon-3d.md](radeon-3d.md) |

**The stages**, in a task of their own after the desktop has started, so that a start never waits for the chip:

1. **Read only:** the chip and its memory carve-out, the state of the memory hubs and engines, the video BIOS and its tables, the display's state (timing
   generator, pipe, scan-out address), the refresh rate counted over a moment. Nothing is written.
2. **Display:** the panel's EDID over AUX; a second and a third picture in the chip's memory beside the firmware's; page flips at vblank; the cursor plane;
   the backlight. The mode stays the firmware's.
3. **Engines:** the PSP loads the SDMA firmware (`raven_sdma.bin`), the SMU powers the engine up, the GART maps system memory for it (VMID 0, one flat table),
   and the SDMA ring starts. From then on each frame's changed rectangles go from the kernel's scene into the next flip buffer by the engine, and the flip
   waits for its fence.

**Three buffers.** A frame goes into a buffer that is neither on screen nor asked for, and its address replaces a flip that has not landed yet. A buffer that
comes back into use is first brought up to date with the rectangles it missed. At the start the driver checks that the pipe takes a replaced flip; if not, it
keeps two buffers and says `gpu: compose failed: ...`. If the pipe takes no flip for 100 ms, the display goes back to the firmware's picture.

**Reloading.** `modreload amdgpu` keeps the chip's state: the old instance waits until its engines are idle and hands a snapshot to the new one, which takes
the display, cursor, backlight and `/dev/dri` over without starting anything anew (the firmware's picture is shown for that moment). `modreload -c amdgpu`
starts cold. While a program has `/dev/dri` open the add-on is neither unloaded nor reloaded; an update of its file waits until the last such program has
closed it.

**When it fails.** Every hook the add-on gives the kernel (the display driver, the backlight, `gpuinfo`, `/dev/dri`) runs through the module guard, and the
kernel drops them when the add-on goes for any reason. Before that, the add-on hands the kernel the register writes that undo its display state
(`vga_set_restore`: the scan-out back at the firmware's picture, the cursor plane off), so a crash also brings the firmware's picture back on screen.

**Firmware.** `data/firmware/amdgpu/` holds AMD's firmware for Raven from linux-firmware, unchanged, with AMD's licence beside it (`LICENSE.amdgpu`): the SDMA's
for the display side, and the graphics engine's for 3D.

The register numbers come from AMD's headers and the bring-up follows Linux's amdgpu driver ([LICENSES.md](../LICENSES.md)).

## Limits

- **The firmware's mode only.** The firmware sets the panel's own mode, and the kernel's buffers stop at 1920x1080. No mode setting, no hotplug of the HDMI
  port: a monitor there is not lit.
- The display microcontroller's features (DMCU, ABM, panel self-refresh) are not touched.
- The brightness keys work where the keyboard sends them as keys; some laptops send them through ACPI instead.
- Only Raven and Picasso. The graphics of Ryzen 7000 and 9000 have a driver that only looks so far ([amdigpu.md](amdigpu.md)), and older Radeon cards of the
  HD 6000 family one of their own ([radeonhd.md](radeonhd.md)).
