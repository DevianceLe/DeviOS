# Graphics

What draws your screen in DeviOS, which graphics chips have a driver and how far each goes, how 3D programs draw, and how to go back to the plainest picture
when a driver gives trouble. For people who try DeviOS on a PC and want to know what to expect; the reference documents linked below go into detail.

## The picture everybody gets

Every PC starts with the picture its firmware sets up. DeviOS's loader asks for it: on a UEFI start the largest 32-bit mode up to 1920x1080 that the firmware
offers, on a BIOS start a mode from the video BIOS's list. The kernel draws into that memory, and the desktop keeps that size until the next start (Settings >
Display shows it: "chosen when the computer starts"). The kernel's buffers stop at 1920x1080.

The compositor, `dv-compositor`, puts windows, wallpaper and taskbar together with the CPU and copies each frame into that picture. That works on any graphics
chip and in QEMU, with two costs: the CPU does all the copying, and a frame can tear because it is written while the monitor shows it.

Where a driver exists, it takes over parts of this: it shows frames by page flip (no tearing), lets the graphics chip do the copies
([gfxaccel.md](gfxaccel.md)), runs 3D for programs, or lights more than one monitor. Every driver keeps the firmware's picture as its way back.

## Which graphics, how far

| Graphics | No tearing | Copies on the chip | 3D for programs | Monitors | Reference |
|---|---|---|---|---|---|
| any (the firmware's picture) | no | no | OpenGL on the CPU | one | this page |
| Intel Gen9 (Skylake to Comet Lake, e.g. UHD Graphics 630) | yes | yes (blitter) | OpenGL on the CPU | one | [intel-driver.md](intel-driver.md) |
| Radeon Vega 8 (Raven, Picasso: Ryzen 2000/3000 with Vega graphics) | yes | yes (SDMA) | **OpenGL on the chip** | one | [radeon-driver.md](radeon-driver.md), [radeon-3d.md](radeon-3d.md) |
| Radeon HD 6000 "Caicos" (e.g. Radeon HD 6450) | no | yes (DMA engine) | OpenGL on the CPU | one | [radeonhd.md](radeonhd.md) |
| Ryzen 7000/9000 graphics | no | no (the driver only looks) | OpenGL on the CPU | one | [amdigpu.md](amdigpu.md) |
| NVIDIA RTX 5060 Ti, RTX 5060 Laptop, RTX 4060 | not yet (one picture a monitor) | yes (copy engine, new) | **Vulkan on the card**, OpenGL on the CPU | **several** | [nvidia.md](nvidia.md), [vulkan.md](vulkan.md) |

Each of these has run on one or a few PCs; other chips of the same family may behave differently. None of the drivers sets a mode of its own except NVIDIA's
monitors' add-on: the resolution is the firmware's.

The NVIDIA driver is a special case: it is NVIDIA's own open kernel driver running as DeviOS add-ons, and **you build it and fetch NVIDIA's firmware and
libraries yourself**, since none of NVIDIA's files are in DeviOS's repository ([nvidia.md](nvidia.md), "What you need"). Without that the card shows the
firmware's picture like any other.

## Finding out what drives your screen

| Command | What it tells |
|---|---|
| `dmesg \| grep -E 'intel:\|gpu:\|radeonhd:\|amdigpu:\|nvidia'` | each driver's lines of this start: what it found, each stage, each failure |
| `intelinfo`, `gpuinfo`, `cat /proc/radeonhd`, `cat /proc/amdigpu` | the state of the Intel, Radeon Vega, Radeon HD and Ryzen drivers |
| `cat /proc/driver/nvidia/devios` | how far the NVIDIA card got |
| `gfxaccel` | whether the compositor's copies go to a chip, and its counters |
| `gpuinfo gl` | who draws 3D programs on a Radeon Vega |
| `sensors` | temperatures, also of the Radeon Vega and the NVIDIA cards |

A line `... failed: <why>` means the driver went back to the firmware's picture at that stage; the desktop goes on.

## 3D programs

**OpenGL** programs draw through Mesa from Alpine's packages. On a Radeon Vega Mesa's Radeon driver draws on the chip; everywhere else Mesa draws with the CPU,
which is fine for small windows and simple scenes and slow for games. Settings > Display ("Use the Radeon for 3D programs") or `gpuinfo gl` switches between
the two. The "3D test" app (package `gl-test`) shows who draws and whether the picture is right. [opengl.md](opengl.md) has the details.

**Vulkan** works on the NVIDIA cards, with NVIDIA's own Vulkan driver, for programs built against glibc ([vulkan.md](vulkan.md)). On other graphics there is no
Vulkan driver yet.

Programs need to speak Wayland: there is no X server ([wayland.md](wayland.md)). Video is decoded by the CPU on every chip.

## The desktop's copies on the chip

Where a driver has an engine, the compositor hands it the plain copies of each frame (opaque windows, the desktop, the wallpaper) and draws shadows, corners
and see-through windows with the CPU at the same time. You see the same picture either way. `gfxaccel off` and `gfxaccel on` switch it at once;
`gfxaccel check on` makes the CPU draw everything again and count the pixels that differ. [gfxaccel.md](gfxaccel.md) has the details.

## Several monitors

DeviOS lights several monitors on the NVIDIA cards, through NVIDIA's own nvidia-modeset built as an add-on. Settings > Displays arranges them, picks the main
screen (the one with the taskbar) and each monitor's mode, and "Use multiple monitors" switches the rest on; windows dock and tile on each monitor.
[multi-monitor.md](multi-monitor.md) says how. On every other chip DeviOS uses the one monitor the firmware lit.

## Display scaling

Settings can make everything larger (the display scale). Wayland programs that know fractional scaling draw sharp at that size; others are scaled by the
compositor ([wayland.md](wayland.md), "Scaling"; [desktop.md](desktop.md)).

## Going back to the firmware's picture

Every driver steps back by itself when something fails while it runs, and most keep a mark during their start: after a start that did not last, they stay
off (or only look) the next time, and the log says why. To switch one off yourself, from the next start on:

| Driver | Off |
|---|---|
| Intel Gen9 | `touch /etc/devios/intel.off`, or `intel=off` in `/etc/devios/cmdline` |
| Radeon Vega 8 | `gpu=off` in `/etc/devios/cmdline` (only the 3D: `gpuinfo gl software`) |
| Radeon HD 6000 | `touch /etc/devios/radeonhd.off`, or `radeonhd=off` |
| Ryzen 7000/9000 | `touch /etc/devios/amdigpu.off`, or `amdigpu=off` |
| NVIDIA, the whole card | remove `/etc/devios/nvidia.on` |
| NVIDIA, only the monitors | `touch /etc/devios/nvidia-heads.off` |
| NVIDIA, only the copy engine | `touch /etc/devios/nvidia-gxa.off` |
| the compositor's use of any engine | `comp.gxa=0` in `/etc/devios/cmdline`, or `gfxaccel off` until the next start |

`/etc/devios/cmdline` is one line with spaces between the settings. If a PC no longer reaches the desktop after a change, [recovery.md](recovery.md) says what
DeviOS does after starts that fail.

## In QEMU

QEMU's `-vga std` gives the firmware's picture, and no driver above finds its chip, so the desktop runs as on any PC without a driver. For developers some
drivers have stand-ins that check every register write and command: `modules.load=intelgfx intel.fake=1` (Intel), `modules.load=amdgpu gpu.fakeflip=1` (the
Radeon's page flips), `gpu.fakedrm=1` (the Radeon's `/dev/dri`, with Mesa's real driver on top), `nvgxa.fake=1` (the NVIDIA copy engine). They prove the code
paths, not the hardware.

## Reference documents

| Document | About |
|---|---|
| [intel-driver.md](intel-driver.md) | Intel Gen9: page flips, the blitter, running without a monitor |
| [radeon-driver.md](radeon-driver.md) | Radeon Vega 8: display, cursor plane, backlight, copy engine |
| [radeon-3d.md](radeon-3d.md) | Radeon Vega 8: graphics engine, GPU memory, Linux's amdgpu interface |
| [radeonhd.md](radeonhd.md) | Radeon HD 6000: the DMA engine and its GART |
| [amdigpu.md](amdigpu.md) | Ryzen 7000/9000: the first look |
| [nvidia.md](nvidia.md), [nvidia-uvm.md](nvidia-uvm.md) | NVIDIA's driver as add-ons; its memory module |
| [vulkan.md](vulkan.md) | Vulkan on NVIDIA cards |
| [opengl.md](opengl.md) | OpenGL programs, the 3D test |
| [gfxaccel.md](gfxaccel.md) | the compositor's copies on the graphics chip |
| [multi-monitor.md](multi-monitor.md) | several monitors |
| [wayland.md](wayland.md) | the Wayland server |
